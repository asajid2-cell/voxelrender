#!/usr/bin/env python3
"""VENPOD stdio MCP wrapper over the in-engine AgentBridge.

Run the engine with VENPOD_AGENT_BRIDGE=1 (optional VENPOD_AGENT_PORT, default
47820; optional VENPOD_AGENT_TOKEN) and register this script as an MCP stdio
server. Each tool opens a short-lived localhost TCP connection to the engine,
sends one JSON command line, and returns the JSON response line as text.
"""

import json
import os
import socket
import sys

HOST = "127.0.0.1"
PORT = int(os.environ.get("VENPOD_AGENT_PORT", "47820"))
TOKEN = os.environ.get("VENPOD_AGENT_TOKEN", "")
PROTOCOL_VERSION = "2024-11-05"


def send_command(cmd, timeout=60.0):
    if TOKEN:
        cmd = dict(cmd)
        cmd["token"] = TOKEN
    payload = (json.dumps(cmd) + "\n").encode("utf-8")
    with socket.create_connection((HOST, PORT), timeout=min(timeout, 10.0)) as sock:
        sock.settimeout(timeout)
        sock.sendall(payload)
        buf = b""
        while b"\n" not in buf:
            chunk = sock.recv(65536)
            if not chunk:
                break
            buf += chunk
    line = buf.split(b"\n", 1)[0]
    if not line:
        return {"ok": False, "error": "empty response from VENPOD bridge"}
    try:
        return json.loads(line.decode("utf-8", errors="replace"))
    except Exception as exc:  # noqa: BLE001
        return {"ok": False, "error": f"invalid json from engine: {exc}", "raw": line.decode("utf-8", errors="replace")}


def tool(name, description, properties=None, required=None):
    return {
        "name": name,
        "description": description,
        "inputSchema": {
            "type": "object",
            "properties": properties or {},
            "required": required or [],
        },
    }


POSE_PROPS = {
    "x": {"type": "number", "description": "World X position."},
    "y": {"type": "number", "description": "World Y position (eye height)."},
    "z": {"type": "number", "description": "World Z position."},
    "yaw": {"type": "number", "description": "Yaw in radians."},
    "pitch": {"type": "number", "description": "Pitch in radians."},
    "flight": {"type": "boolean", "description": "Flight mode on/off."},
    "speed": {"type": "number", "description": "Camera speed in units/second (default 50)."},
}

TOOLS = [
    tool("venpod_state", "Current VENPOD state: frame, camera pose, world readiness, startup hold, pause, far-SVO state, run_active."),
    tool(
        "venpod_camera",
        "Teleport the camera (and/or set yaw/pitch/flight/speed). Resets streaming residency camera state and zeroes vertical velocity. yaw/pitch are radians.",
        POSE_PROPS,
    ),
    tool(
        "venpod_input",
        "Inject real input state (exclusive control): held keys (e.g. ['W'], ['W','LShift'], ['Space']) and per-frame mouse-look pixels (dx,dy). Optional frames auto-clears after N frames; omit to hold until venpod_clear_input.",
        {
            "keys": {"type": "array", "items": {"type": "string"}},
            "frames": {"type": "integer", "minimum": 1},
            "dx": {"type": "number", "description": "Per-frame mouse X delta in pixels."},
            "dy": {"type": "number", "description": "Per-frame mouse Y delta in pixels."},
        },
    ),
    tool("venpod_clear_input", "Release all injected keys and mouse-look deltas."),
    tool(
        "venpod_run",
        "Engine-timed scenario run: optional teleport, wait for world readiness + settle_frames, hold keys / per-frame mouse delta for N frames with fixed dt (default 16.6667 ms), then return pose/motion and perf stats (p50/p95/p99, worst frames).",
        {
            **POSE_PROPS,
            "frames": {"type": "integer", "minimum": 1, "description": "Drive frames (required)."},
            "settle_frames": {"type": "integer", "minimum": 0, "description": "Frames to wait after ready before driving (default 30)."},
            "ready_timeout_frames": {"type": "integer", "minimum": 1, "description": "Max frames to wait for readiness (default 1800)."},
            "fixed_dt_ms": {"type": "number", "description": "Fixed simulation dt in ms (default 16.6667)."},
            "keys": {"type": "array", "items": {"type": "string"}, "description": "Keys held during the drive window."},
            "mouse_dx": {"type": "number", "description": "Per-frame mouse X delta (pixels)."},
            "mouse_dy": {"type": "number", "description": "Per-frame mouse Y delta (pixels)."},
            "worst_k": {"type": "integer", "description": "How many worst frames to include (default 5)."},
        },
        ["frames"],
    ),
    tool(
        "venpod_perf",
        "Query engine telemetry ring (independent of runtime logging): frame-interval and phase-breakdown percentiles (p50/p95/p99), over-budget counts, ownership counters, worst frames.",
        {
            "last_n": {"type": "integer", "minimum": 1, "description": "Most recent N frames (default 120)."},
            "since_frame": {"type": "integer", "minimum": 0, "description": "Start frame (inclusive)."},
            "until_frame": {"type": "integer", "minimum": 0, "description": "End frame (inclusive)."},
            "worst_k": {"type": "integer", "description": "How many worst frames to include (default 5)."},
        },
    ),
    tool("venpod_pause", "Open the pause menu (pauses the game loop input/movement)."),
    tool("venpod_resume", "Close the pause menu."),
    tool("venpod_exit", "Ask the engine to exit cleanly."),
]


def call_tool(name, args):
    args = args or {}
    if name == "venpod_state":
        return send_command({"cmd": "state"})
    if name == "venpod_camera":
        cmd = {"cmd": "camera"}
        cmd.update({k: v for k, v in args.items() if v is not None})
        return send_command(cmd)
    if name == "venpod_input":
        cmd = {"cmd": "input"}
        cmd.update({k: v for k, v in args.items() if v is not None})
        return send_command(cmd)
    if name == "venpod_clear_input":
        return send_command({"cmd": "clear_input"})
    if name == "venpod_run":
        cmd = {"cmd": "run"}
        cmd.update({k: v for k, v in args.items() if v is not None})
        return send_command(cmd, timeout=1800.0)
    if name == "venpod_perf":
        cmd = {"cmd": "perf"}
        cmd.update({k: v for k, v in args.items() if v is not None})
        return send_command(cmd)
    if name == "venpod_pause":
        return send_command({"cmd": "pause"})
    if name == "venpod_resume":
        return send_command({"cmd": "resume"})
    if name == "venpod_exit":
        return send_command({"cmd": "exit"})
    return {"ok": False, "error": f"unknown tool {name}"}


def reply(mid, result=None, error=None):
    msg = {"jsonrpc": "2.0", "id": mid}
    if error is not None:
        msg["error"] = error
    else:
        msg["result"] = result
    sys.stdout.write(json.dumps(msg) + "\n")
    sys.stdout.flush()


def handle(msg):
    method = msg.get("method")
    mid = msg.get("id")
    params = msg.get("params") or {}
    if method == "initialize":
        return reply(
            mid,
            {
                "protocolVersion": PROTOCOL_VERSION,
                "capabilities": {"tools": {}},
                "serverInfo": {"name": "venpod", "version": "0.1.0"},
            },
        )
    if method == "notifications/initialized":
        return
    if method == "ping":
        return reply(mid, {})
    if method == "tools/list":
        return reply(mid, {"tools": TOOLS})
    if method == "tools/call":
        name = params.get("name", "")
        args = params.get("arguments") or {}
        try:
            resp = call_tool(name, args)
        except Exception as exc:  # noqa: BLE001
            resp = {"ok": False, "error": f"{type(exc).__name__}: {exc}"}
        is_error = not bool(resp.get("ok", True))
        return reply(
            mid,
            {
                "content": [{"type": "text", "text": json.dumps(resp, indent=2)}],
                "isError": is_error,
            },
        )
    if mid is not None:
        return reply(mid, error={"code": -32601, "message": f"unknown method {method}"})


def main():
    for raw in sys.stdin:
        raw = raw.strip()
        if not raw:
            continue
        try:
            msg = json.loads(raw)
        except Exception:  # noqa: BLE001
            continue
        handle(msg)


if __name__ == "__main__":
    main()
