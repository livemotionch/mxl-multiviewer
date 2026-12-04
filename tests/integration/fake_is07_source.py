#!/usr/bin/env python3
"""A small IS-07 Events WebSocket source for the tally integration test (stdlib only).

WebSocket on WS_PORT at /x-nmos/events/ws: answers "subscription" with the current state of
every subscribed source, "health" with a health message, and pushes a state message to every
connection subscribed to a source when it changes. A control API on CONTROL_PORT:

  POST /state?source=<id>&value=true|false   set a boolean source (pushed at once)
  POST /stop                                 close every connection and stop listening
  POST /start                                listen again
  POST /mute | /unmute                       stop / resume sending anything (health included)
  GET  /log                                  {"subscriptions": [[ids]...], "health": n, "connections": n}

Usage: fake_is07_source.py WS_PORT CONTROL_PORT
"""
import base64
import hashlib
import json
import socket
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, urlparse

GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"
LOCK = threading.Lock()
STATES = {}
CONNS = []
LOG = {"subscriptions": [], "health": 0}
MUTED = threading.Event()
LISTENER = {"sock": None}


def tai_now():
    t = time.time() + 37
    return f"{int(t)}:{int((t % 1) * 1e9)}"


def frame(text):
    data = text.encode()
    head = bytes([0x81])
    if len(data) < 126:
        head += bytes([len(data)])
    elif len(data) < 65536:
        head += bytes([126]) + struct.pack(">H", len(data))
    else:
        head += bytes([127]) + struct.pack(">Q", len(data))
    return head + data


def recv_exact(sock, n):
    out = b""
    while len(out) < n:
        chunk = sock.recv(n - len(out))
        if not chunk:
            raise ConnectionError("closed")
        out += chunk
    return out


def read_frame(sock):
    b1, b2 = recv_exact(sock, 2)
    opcode = b1 & 0x0F
    length = b2 & 0x7F
    if length == 126:
        length = struct.unpack(">H", recv_exact(sock, 2))[0]
    elif length == 127:
        length = struct.unpack(">Q", recv_exact(sock, 8))[0]
    mask = recv_exact(sock, 4) if b2 & 0x80 else b"\0\0\0\0"
    payload = bytearray(recv_exact(sock, length))
    for i in range(len(payload)):
        payload[i] ^= mask[i % 4]
    return opcode, bytes(payload)


def state_message(source, value):
    now = tai_now()
    return json.dumps({
        "identity": {"source_id": source, "flow_id": source},
        "event_type": "boolean",
        "timing": {"creation_timestamp": now, "origin_timestamp": now},
        "payload": {"value": value},
        "message_type": "state",
    })


class Conn:
    def __init__(self, sock):
        self.sock = sock
        self.sources = []
        self.send_lock = threading.Lock()

    def send(self, text):
        if MUTED.is_set():
            return
        with self.send_lock:
            try:
                self.sock.sendall(frame(text))
            except OSError:
                pass

    def close(self):
        try:
            self.sock.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        self.sock.close()


def serve_conn(sock):
    try:
        request = b""
        while b"\r\n\r\n" not in request:
            chunk = sock.recv(4096)
            if not chunk:
                return
            request += chunk
        headers = {}
        for line in request.decode(errors="replace").split("\r\n")[1:]:
            if ":" in line:
                k, v = line.split(":", 1)
                headers[k.strip().lower()] = v.strip()
        accept = base64.b64encode(hashlib.sha1((headers.get("sec-websocket-key", "") + GUID).encode()).digest()).decode()
        sock.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                      f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode())
    except OSError:
        return
    conn = Conn(sock)
    with LOCK:
        CONNS.append(conn)
    try:
        while True:
            opcode, payload = read_frame(sock)
            if opcode == 8:
                break
            if opcode == 9:
                with conn.send_lock:
                    sock.sendall(bytes([0x8A, len(payload)]) + payload)
                continue
            if opcode != 1:
                continue
            cmd = json.loads(payload.decode())
            if cmd.get("command") == "subscription":
                with LOCK:
                    conn.sources = list(cmd.get("sources", []))
                    LOG["subscriptions"].append(conn.sources)
                    current = [(s, STATES[s]) for s in conn.sources if s in STATES]
                for source, value in current:
                    conn.send(state_message(source, value))
            elif cmd.get("command") == "health":
                with LOCK:
                    LOG["health"] += 1
                conn.send(json.dumps({"message_type": "health",
                                      "timing": {"origin_timestamp": cmd.get("timestamp", tai_now()), "creation_timestamp": tai_now()}}))
    except (OSError, ConnectionError, ValueError):
        pass
    finally:
        with LOCK:
            if conn in CONNS:
                CONNS.remove(conn)
        conn.close()


def listen(port):
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", port))
    srv.listen(16)
    LISTENER["sock"] = srv

    def accept_loop():
        while True:
            try:
                sock, _ = srv.accept()
            except OSError:
                return
            threading.Thread(target=serve_conn, args=(sock,), daemon=True).start()

    threading.Thread(target=accept_loop, daemon=True).start()


def stop():
    srv = LISTENER["sock"]
    LISTENER["sock"] = None
    if srv is not None:
        try:
            srv.shutdown(socket.SHUT_RDWR)
        except OSError:
            pass
        srv.close()
    with LOCK:
        conns = list(CONNS)
        CONNS.clear()
    for conn in conns:
        conn.close()


class Control(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def reply(self, body):
        data = json.dumps(body).encode()
        self.send_response(200)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        with LOCK:
            self.reply({"subscriptions": LOG["subscriptions"], "health": LOG["health"], "connections": len(CONNS)})

    def do_POST(self):
        url = urlparse(self.path)
        if url.path == "/state":
            q = parse_qs(url.query)
            source = q["source"][0]
            value = q["value"][0] == "true"
            with LOCK:
                STATES[source] = value
                targets = [c for c in CONNS if source in c.sources]
            for conn in targets:
                conn.send(state_message(source, value))
        elif url.path == "/stop":
            stop()
        elif url.path == "/start":
            if LISTENER["sock"] is None:
                listen(WS_PORT)
        elif url.path == "/mute":
            MUTED.set()
        elif url.path == "/unmute":
            MUTED.clear()
        self.reply({"ok": True})


if __name__ == "__main__":
    WS_PORT = int(sys.argv[1])
    listen(WS_PORT)
    ThreadingHTTPServer(("127.0.0.1", int(sys.argv[2])), Control).serve_forever()
