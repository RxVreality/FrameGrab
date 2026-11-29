#!/usr/bin/env python3
"""A stand-in for the Steam client's debugging port, for tests/test_frame_run.sh: answers /json with one
"SharedJSContext" page and its WebSocket answers Runtime.evaluate, so install.sh's steam-shortcut.py runs end to end.
Every expression it gets is appended to the log file; "AddShortcut" calls get appid 3123456789 back.

  fake_steam.py <port> <log file>
"""
import base64
import hashlib
import json
import socket
import struct
import sys
import threading

PORT = int(sys.argv[1])
LOG = sys.argv[2]


def exactly(c, n):
    b = b""
    while len(b) < n:
        chunk = c.recv(n - len(b))
        if not chunk:
            raise EOFError
        b += chunk
    return b


def send(c, text):
    data = text.encode()
    head = bytes([0x81])
    n = len(data)
    if n < 126:
        head += bytes([n])
    elif n < 65536:
        head += bytes([126]) + struct.pack(">H", n)
    else:
        head += bytes([127]) + struct.pack(">Q", n)
    c.sendall(head + data)


def recv(c):
    b0, b1 = exactly(c, 2)
    n = b1 & 0x7F
    if n == 126:
        n = struct.unpack(">H", exactly(c, 2))[0]
    elif n == 127:
        n = struct.unpack(">Q", exactly(c, 8))[0]
    mask = exactly(c, 4) if b1 & 0x80 else b"\0\0\0\0"
    data = bytes(b ^ mask[i % 4] for i, b in enumerate(exactly(c, n)))
    if b0 & 0x0F == 8:
        raise EOFError
    return data.decode()


def serve(c):
    try:
        head = b""
        while b"\r\n\r\n" not in head:
            head += exactly(c, 1)
        lines = head.decode().split("\r\n")
        path = lines[0].split(" ")[1]
        headers = {k.lower(): v for k, v in (l.split(": ", 1) for l in lines[1:] if ": " in l)}
        if path == "/json":
            body = json.dumps([{"title": "SharedJSContext",
                                "webSocketDebuggerUrl": "ws://127.0.0.1:%d/devtools/page/1" % PORT}]).encode()
            c.sendall(b"HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
            return
        key = headers["sec-websocket-key"]
        accept = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest())
        c.sendall(b"HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                  b"Sec-WebSocket-Accept: " + accept + b"\r\n\r\n")
        while True:
            msg = json.loads(recv(c))
            expr = msg["params"]["expression"]
            with open(LOG, "a") as f:
                f.write(expr.replace("\n", " ") + "\n")
            value = 3123456789 if "AddShortcut" in expr else 1
            send(c, json.dumps({"id": msg["id"], "result": {"result": {"type": "number", "value": value}}}))
    except (EOFError, OSError, KeyError, ValueError):
        pass
    finally:
        c.close()


s = socket.socket()
s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
s.bind(("127.0.0.1", PORT))
s.listen(8)
while True:
    conn, _ = s.accept()
    threading.Thread(target=serve, args=(conn,), daemon=True).start()
