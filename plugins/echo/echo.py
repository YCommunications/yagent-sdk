#!/usr/bin/env python3
# Y-agent SDK
# Copyright (c) 2026 Y Communications Corp. All rights reserved.
#
# Part of the Y-Agent SDK. You may use, modify and redistribute this file,
# in source or binary form, only for use with the Y Network, provided this
# notice is retained. The current license can be obtained at:
#     https://y-communications.com/licenses/Y-Agent-License-1.0.html
#
# SPDX-License-Identifier: Y-Agent-License-1.0

"""y-echo — reference plugin for the Y Agent plugin protocol (v1).

When you send "/echo <text>" from a paired peer, this plugin replies with
"<text>". That's it — the value of this file is that it shows every part
of the wire contract end-to-end with no third-party dependencies.

Wire contract (mirror of desktop/agent/include/agent/plugin_proto.h):
  * Framing: [u32 BE length][CBOR map]
  * Envelope: {"v":u8, "k":u8, "id":u64, "p":map?}
  * Kinds the plugin SENDS:
      Register   = 0x01
      Heartbeat  = 0x03
      ReplyText  = 0x10
      Unregister = 0x02
  * Kinds the plugin RECEIVES:
      RegisterAck   = 0x81
      HeartbeatAck  = 0x83
      ReplyAck      = 0x84
      UnregisterAck = 0x82
      Deliver       = 0x90
      DeliverCancel = 0x91
      BindNotice    = 0x92
      UnbindNotice  = 0x93
      Error         = 0xFE

The CBOR subset (major types 0, 2, 3, 4, 5, plus the simple values
false/true/null) is implemented inline so this script runs on stock
Python 3.9+ without `pip install cbor2`.

Runs on macOS, Linux and Windows. The daemon's plugin socket is a
Unix-domain socket on all three; Python's `socket` module does not offer
AF_UNIX on Windows, so `unix_connect()` makes that one connect() call
through Winsock directly (ctypes, still no dependencies).
"""

from __future__ import annotations

import argparse
import json
import os
import platform
import socket
import struct
import sys
import threading
import time
from pathlib import Path

# ---------------------------------------------------------------------------
# CBOR encoder / decoder — minimal subset matching the C++ plugin codec.
# ---------------------------------------------------------------------------

def _emit_typed(out: bytearray, major: int, arg: int) -> None:
    mt = (major & 7) << 5
    if arg < 24:
        out.append(mt | arg)
    elif arg < 0x100:
        out.append(mt | 24)
        out.append(arg)
    elif arg < 0x10000:
        out.append(mt | 25)
        out += arg.to_bytes(2, "big")
    elif arg < 0x1_0000_0000:
        out.append(mt | 26)
        out += arg.to_bytes(4, "big")
    else:
        out.append(mt | 27)
        out += arg.to_bytes(8, "big")


def cbor_encode(value, out: bytearray | None = None) -> bytearray:
    if out is None:
        out = bytearray()
    if value is True:
        out.append(0xF5)
    elif value is False:
        out.append(0xF4)
    elif value is None:
        out.append(0xF6)
    elif isinstance(value, bool):  # caught above; here for safety
        out.append(0xF5 if value else 0xF4)
    elif isinstance(value, int):
        if value < 0:
            raise ValueError("signed ints not supported by this codec")
        _emit_typed(out, 0, value)
    elif isinstance(value, (bytes, bytearray, memoryview)):
        b = bytes(value)
        _emit_typed(out, 2, len(b))
        out += b
    elif isinstance(value, str):
        b = value.encode("utf-8")
        _emit_typed(out, 3, len(b))
        out += b
    elif isinstance(value, list):
        _emit_typed(out, 4, len(value))
        for item in value:
            cbor_encode(item, out)
    elif isinstance(value, dict):
        _emit_typed(out, 5, len(value))
        for k, v in value.items():
            cbor_encode(k, out)
            cbor_encode(v, out)
    else:
        raise TypeError(f"unsupported CBOR type: {type(value).__name__}")
    return out


def cbor_decode(buf: bytes):
    pos = [0]

    def head():
        b = buf[pos[0]]
        pos[0] += 1
        major = b >> 5
        info = b & 0x1F
        if info < 24:
            return major, info
        size = {24: 1, 25: 2, 26: 4, 27: 8}.get(info)
        if size is None:
            raise ValueError(f"unsupported argument {info}")
        v = int.from_bytes(buf[pos[0]:pos[0] + size], "big")
        pos[0] += size
        return major, v

    def item():
        major, arg = head()
        if major == 0:
            return arg
        if major == 1:
            raise ValueError("signed ints not supported by this codec")
        if major == 2:
            v = bytes(buf[pos[0]:pos[0] + arg])
            pos[0] += arg
            return v
        if major == 3:
            v = buf[pos[0]:pos[0] + arg].decode("utf-8")
            pos[0] += arg
            return v
        if major == 4:
            return [item() for _ in range(arg)]
        if major == 5:
            return {item(): item() for _ in range(arg)}
        if major == 7:
            if arg == 20:
                return False
            if arg == 21:
                return True
            if arg == 22:
                return None
            raise ValueError(f"unsupported simple value {arg}")
        raise ValueError(f"unsupported major type {major}")

    return item()


# ---------------------------------------------------------------------------
# Plugin protocol constants
# ---------------------------------------------------------------------------

PROTOCOL_VERSION = 1

K_REGISTER         = 0x01
K_UNREGISTER       = 0x02
K_HEARTBEAT        = 0x03
K_REPLY_TEXT       = 0x10
K_REGISTER_ACK     = 0x81
K_UNREGISTER_ACK   = 0x82
K_HEARTBEAT_ACK    = 0x83
K_REPLY_ACK        = 0x84
K_DELIVER          = 0x90
K_DELIVER_CANCEL   = 0x91
K_BIND_NOTICE      = 0x92
K_UNBIND_NOTICE    = 0x93
K_ERROR            = 0xFE

HEARTBEAT_INTERVAL_S = 15.0


IS_WINDOWS = platform.system() == "Windows"


def _windows_app_dir(name: str) -> Path:
    """%LOCALAPPDATA%\\Y-agent\\<name> — plugin_util's user_data_dir()."""
    base = os.environ.get("LOCALAPPDATA") or os.environ.get("TEMP") or "."
    return Path(base) / "Y-agent" / name


def default_socket_path() -> str:
    """Mirror plugin_ipc's default_socket_path() (the daemon's own default).

    A daemon installed as a service listens elsewhere: pass --socket, or set
    YAGENTD_PLUGIN_SOCKET (on Windows, the service's socket is
    %ProgramData%\\Y-agent\\run\\yagentd\\plugins\\yagentd-plugins.sock).
    """
    env = os.environ.get("YAGENTD_PLUGIN_SOCKET")
    if env:
        return env
    if IS_WINDOWS:
        return str(_windows_app_dir("run") / "yagentd-plugins.sock")
    if platform.system() == "Darwin":
        home = Path.home()
        return str(home / "Library" / "Caches" / "com.ycomm.yagentd" /
                   "yagentd-plugins.sock")
    xdg = os.environ.get("XDG_RUNTIME_DIR")
    if xdg:
        return os.path.join(xdg, "yagentd-plugins.sock")
    return f"/tmp/yagentd-plugins-{os.getuid()}.sock"


def unix_connect(path: str) -> socket.socket:
    """A connected Unix-domain stream socket to `path`.

    Windows 10 1803+ has AF_UNIX, but Python's socket module does not expose
    it there: the socket is created by number and connect() goes straight to
    Winsock. Everything after that (sendall, recv, shutdown, close) is the
    ordinary socket object.
    """
    if not IS_WINDOWS:
        sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        try:
            sock.connect(path)
        except OSError:
            sock.close()
            raise
        return sock

    import ctypes

    class SockaddrUn(ctypes.Structure):
        _fields_ = [("sun_family", ctypes.c_ushort),
                    ("sun_path", ctypes.c_char * 108)]

    raw = path.encode("utf-8")
    if len(raw) >= 108:
        raise OSError(f"socket path longer than 107 bytes: {path}")
    # use_last_error: ctypes saves the error right after the call, before
    # anything else on this thread can overwrite it.
    ws2 = ctypes.WinDLL("ws2_32", use_last_error=True)
    ws2.connect.argtypes = [ctypes.c_size_t, ctypes.c_void_p, ctypes.c_int]

    af_unix = 1
    sock = socket.socket(af_unix, socket.SOCK_STREAM)  # also starts Winsock
    addr = SockaddrUn(af_unix, raw)
    if ws2.connect(sock.fileno(), ctypes.byref(addr), ctypes.sizeof(addr)) != 0:
        err = ctypes.get_last_error()
        sock.close()
        if not os.path.exists(path):
            raise FileNotFoundError(f"no daemon socket at {path} (is yagentd running?)")
        if err == 10013:  # WSAEACCES: connecting needs write access to the file
            raise PermissionError(f"access denied to {path}")
        raise ConnectionRefusedError(f"cannot connect to {path} (WSA error {err})")
    return sock


# ---------------------------------------------------------------------------
# Plugin client — connect / register / heartbeat / read loop / reconnect
# ---------------------------------------------------------------------------

class PluginClient:
    def __init__(self, socket_path: str, plugin_id: str, token: str,
                 skill_handlers: dict, sdk_name: str = "y-echo",
                 sdk_version: str = "0.1.0") -> None:
        self.socket_path = socket_path
        self.plugin_id = plugin_id
        self.token = token
        self.skill_handlers = skill_handlers
        self.sdk_name = sdk_name
        self.sdk_version = sdk_version

        self._sock: socket.socket | None = None
        self._write_lock = threading.Lock()
        self._stop = threading.Event()
        self._next_id = 0
        self._next_lock = threading.Lock()

    # ----- framing helpers -----

    def _allocate_id(self) -> int:
        with self._next_lock:
            self._next_id += 1
            return self._next_id

    def _send_frame(self, frame: dict) -> bool:
        payload = bytes(cbor_encode(frame))
        with self._write_lock:
            if self._sock is None:
                return False
            try:
                self._sock.sendall(struct.pack(">I", len(payload)) + payload)
                return True
            except OSError:
                return False

    def _read_frame(self):
        sock = self._sock
        if sock is None:
            return None
        try:
            hdr = self._read_exact(sock, 4)
            if hdr is None:
                return None
            (length,) = struct.unpack(">I", hdr)
            # 10 MiB hard cap per PLUGIN_PROTOCOL.md §2. The daemon never
            # emits frames larger than this; anything claiming to be bigger
            # is corruption or a hostile peer.
            if length == 0 or length > (10 * 1024 * 1024):
                return None
            body = self._read_exact(sock, length)
            if body is None:
                return None
            frame = cbor_decode(body)
        except OSError:
            return None
        except (ValueError, IndexError, TypeError, KeyError):
            # A malformed frame: drop the connection and reconnect, as for a
            # bad length.
            return None
        return frame if isinstance(frame, dict) else None

    @staticmethod
    def _read_exact(sock: socket.socket, n: int):
        buf = bytearray()
        while len(buf) < n:
            try:
                chunk = sock.recv(n - len(buf))
            except OSError:
                return None
            if not chunk:
                return None
            buf += chunk
        return bytes(buf)

    # ----- session lifecycle -----

    def _connect(self) -> None:
        self._sock = unix_connect(self.socket_path)

    def _close(self) -> None:
        sock = self._sock
        self._sock = None
        if sock is not None:
            try:
                sock.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            try:
                sock.close()
            except OSError:
                pass

    def _send_register(self) -> bool:
        skills = []
        for name, fn in self.skill_handlers.items():
            skills.append({
                "name": name,
                "description": (fn.__doc__ or "").strip().splitlines()[0]
                                if fn.__doc__ else "",
                "pattern": "",
                "args_help": "",
                "needs_text": False,
                "needs_session_history": False,
                "capabilities": {},
            })
        register = {
            "v": PROTOCOL_VERSION,
            "k": K_REGISTER,
            "id": self._allocate_id(),
            "p": {
                "plugin_id":    self.plugin_id,
                "plugin_token": self.token,
                "protocol_v":   PROTOCOL_VERSION,
                "sdk_name":     self.sdk_name,
                "sdk_version":  self.sdk_version,
                "capabilities": {
                    "max_inbound_bytes": 10 * 1024 * 1024,
                    "languages":         [],
                },
                "skills":        skills,
                "bind_sessions": [],
            },
        }
        return self._send_frame(register)

    def _send_heartbeat(self) -> bool:
        return self._send_frame({
            "v": PROTOCOL_VERSION,
            "k": K_HEARTBEAT,
            "id": self._allocate_id(),
        })

    def _send_reply(self, message_id: str, session_id: str, text: str) -> bool:
        return self._send_frame({
            "v": PROTOCOL_VERSION,
            "k": K_REPLY_TEXT,
            "id": self._allocate_id(),
            "p": {
                "message_id":   message_id,
                "session_id":   session_id,
                "text":         text,
                "expires_at":   0,
                "acknowledged": False,
            },
        })

    # ----- worker threads -----

    def _heartbeat_loop(self, sock: socket.socket) -> None:
        # Fire-and-forget; the daemon's read loop tracks last_heartbeat. One
        # thread per connection: it ends with the socket it was started for,
        # or a reconnect would leave it beating on the next one.
        while not self._stop.is_set():
            if self._stop.wait(HEARTBEAT_INTERVAL_S):
                break
            if self._sock is not sock or not self._send_heartbeat():
                # Socket gone — outer reconnect loop will notice.
                break

    def _handle_deliver(self, payload: dict) -> None:
        cmd = payload.get("command_name", "") or ""
        handler = self.skill_handlers.get(cmd)
        if handler is None:
            # We were dispatched via a primary binding (no slash routing) or
            # by an unknown command. The plugin doesn't own that skill;
            # reply politely so the peer isn't left waiting.
            reply = (f"y-echo doesn't handle /{cmd}." if cmd
                     else "y-echo only handles /echo. Try: /echo hello")
        else:
            try:
                reply = handler(payload)
            except Exception as exc:  # noqa: BLE001 — surface plugin errors
                reply = f"echo plugin error: {exc}"
        self._send_reply(
            message_id=payload.get("message_id", ""),
            session_id=payload.get("session_id", ""),
            text=reply,
        )

    # ----- main loop with reconnect / backoff -----

    def run(self) -> int:
        backoff = 1.0
        log = sys.stderr
        while not self._stop.is_set():
            try:
                self._connect()
                if not self._send_register():
                    raise RuntimeError("send Register failed")
                ack = self._read_frame()
                if ack is None:
                    raise RuntimeError("disconnect before RegisterAck")
                if ack.get("k") == K_ERROR:
                    err = ack.get("p", {})
                    log.write(f"[y-echo] daemon rejected Register: "
                              f"code={err.get('code')} "
                              f"{err.get('message', '')}\n")
                    self._close()
                    # Authentication errors are persistent — back off more.
                    self._stop.wait(min(backoff, 30.0))
                    backoff = min(backoff * 2, 60.0)
                    continue
                if ack.get("k") != K_REGISTER_ACK:
                    raise RuntimeError(f"unexpected ack kind {ack.get('k')!r}")
                ack_p = ack.get("p", {}) or {}
                log.write(f"[y-echo] registered against yagentd "
                          f"{ack_p.get('agent_version', '?')} via "
                          f"{self.socket_path}\n")
                backoff = 1.0

                hb_thread = threading.Thread(target=self._heartbeat_loop,
                                             args=(self._sock,), daemon=True)
                hb_thread.start()

                while not self._stop.is_set():
                    frame = self._read_frame()
                    if frame is None:
                        break
                    kind = frame.get("k")
                    payload = frame.get("p", {}) or {}
                    if kind == K_DELIVER:
                        self._handle_deliver(payload)
                    elif kind == K_HEARTBEAT_ACK:
                        pass  # quiet
                    elif kind == K_REPLY_ACK:
                        pass  # this minimal sample does not keep reply state
                    elif kind == K_DELIVER_CANCEL:
                        log.write(f"[y-echo] deliver cancel "
                                  f"({payload.get('reason', '')})\n")
                    elif kind == K_BIND_NOTICE:
                        log.write(f"[y-echo] bound to session "
                                  f"{payload.get('session_id', '')[:8]} "
                                  f"skill="
                                  f"{payload.get('bound_skill') or '(primary)'}"
                                  f"\n")
                    elif kind == K_UNBIND_NOTICE:
                        log.write(f"[y-echo] unbound from session "
                                  f"{payload.get('session_id', '')[:8]} "
                                  f"skill="
                                  f"{payload.get('bound_skill') or '(primary)'}"
                                  f"\n")
                    elif kind == K_ERROR:
                        log.write(f"[y-echo] daemon error: "
                                  f"code={payload.get('code')} "
                                  f"{payload.get('message', '')}\n")
                    elif kind is not None:
                        log.write(f"[y-echo] ignoring unknown kind "
                                  f"{kind!r}\n")
            except (OSError, RuntimeError, ValueError, TypeError, AttributeError) as exc:
                # The last three: a frame of the wrong shape (a payload that
                # is not a map, say). Reconnect, as for a lost connection.
                log.write(f"[y-echo] {exc}\n")
            finally:
                self._close()

            if self._stop.is_set():
                break
            log.write(f"[y-echo] reconnecting in {backoff:.0f}s\n")
            log.flush()
            self._stop.wait(backoff)
            backoff = min(backoff * 2, 60.0)
        return 0

    def stop(self) -> None:
        self._stop.set()
        # Wake a read blocked in recv(). On Windows only closing the socket
        # does that (shutdown alone does not), so close it.
        self._close()


# ---------------------------------------------------------------------------
# Skill handlers
# ---------------------------------------------------------------------------

def skill_echo(payload: dict) -> str:
    """Echo the user's text back verbatim."""
    args = (payload.get("command_args") or "").strip()
    if not args:
        return "Usage: /echo <text>  — I'll echo whatever you send."
    return args


# ---------------------------------------------------------------------------
# Entry point
# ---------------------------------------------------------------------------

def default_config_path() -> Path:
    if IS_WINDOWS:
        return _windows_app_dir("y-echo") / "config.json"
    if platform.system() == "Darwin":
        return (Path.home() / "Library" / "Application Support" /
                "com.ycomm.y-echo" / "config.json")
    xdg = os.environ.get("XDG_CONFIG_HOME")
    base = Path(xdg) if xdg else Path.home() / ".config"
    return base / "y-echo" / "config.json"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="y-echo example plugin")
    parser.add_argument("--config",  default=str(default_config_path()),
                        help="config file path")
    parser.add_argument("--socket",  default=None,
                        help="daemon plugin socket (overrides config)")
    parser.add_argument("--token",   default=None,
                        help="plugin token (overrides config)")
    parser.add_argument("--plugin-id", default=None,
                        help="plugin id (default: from config or 'y-echo')")
    args = parser.parse_args(argv)

    cfg_path = Path(args.config)
    cfg: dict = {}
    if cfg_path.exists():
        try:
            cfg = json.loads(cfg_path.read_text(encoding="utf-8-sig"))
        except (json.JSONDecodeError, UnicodeDecodeError) as exc:
            sys.stderr.write(f"[y-echo] failed to parse {cfg_path}: {exc}\n")
            return 1

    plugin_id   = args.plugin_id or cfg.get("id", "y-echo")
    token       = args.token     or cfg.get("token")
    socket_path = args.socket    or cfg.get("daemon_socket") or \
                  default_socket_path()

    if not token:
        sys.stderr.write(
            "[y-echo] no token configured. Run register.sh (register.ps1 on\n"
            "         Windows) first, or pass\n"
            "         --token <token>. Expected config file:\n"
            f"           {cfg_path}\n")
        return 1

    sys.stderr.write(f"[y-echo] connecting to {socket_path} as '{plugin_id}'\n")

    client = PluginClient(
        socket_path=socket_path,
        plugin_id=plugin_id,
        token=token,
        skill_handlers={"echo": skill_echo},
    )
    # The client runs on a worker thread and the main thread only waits: on
    # Windows, Ctrl+C does not interrupt a blocking recv(), but it does reach
    # a main thread sleeping in join().
    # A worker that died of an exception leaves rc at 1, so a service
    # manager's Restart=on-failure brings the plugin back.
    result = {"rc": 1}

    def work() -> None:
        result["rc"] = client.run()

    worker = threading.Thread(target=work, daemon=True)
    worker.start()
    try:
        while worker.is_alive():
            worker.join(0.5)
    except KeyboardInterrupt:
        sys.stderr.write("\n[y-echo] interrupted\n")
        client.stop()
        worker.join(2.0)
        return 0
    return result["rc"]


if __name__ == "__main__":
    sys.exit(main())
