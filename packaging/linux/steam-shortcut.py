#!/usr/bin/env python3
"""Puts FrameGrab in the Steam library, talking to the running Steam client through its own debugging port
(127.0.0.1:8080: SteamOS starts Steam with -cef-enable-debugging). Only the Python standard library.

Started from the library, FrameGrab is a "game" to the Frame: gamescope shows its window on the Frame's virtual
screen, with theater mode, distance and curvature, which is the whole point.

  steam-shortcut.py add <name> <exe> <start dir>   prints the shortcut's appid; finds an existing one by its exe or
                                                    name instead of making a second
  steam-shortcut.py resolution <appid> <WxH>        the size gamescope gives the window (its default is 1280x720)
  steam-shortcut.py art <appid> <icon> <folder>     its icon, and the library pictures in the folder (capsule.png,
                                                    wide.png, hero.png, logo.png)
  steam-shortcut.py remove <name>                   takes the shortcut out of the library, pictures too
Exit code 2: Steam isn't reachable.
"""
import base64
import json
import os
import socket
import struct
import sys
import urllib.request

PORT = int(os.environ.get("STEAM_CEF_PORT", "8080"))


# Steam's kinds of library picture (SetCustomArtworkForApp): the tall capsule, the banner behind a game's page, the
# name drawn on that banner, and the wide capsule.
ART = ((0, "capsule.png"), (1, "hero.png"), (2, "logo.png"), (3, "wide.png"))


class Unreachable(Exception):
    pass


def js_context():
    try:
        with urllib.request.urlopen("http://127.0.0.1:%d/json" % PORT, timeout=5) as r:
            targets = json.load(r)
    except (OSError, ValueError) as e:
        raise Unreachable("Steam's debugging port %d isn't answering (%s)" % (PORT, e))
    for t in targets:
        if t.get("title") == "SharedJSContext":
            return t["webSocketDebuggerUrl"]
    raise Unreachable("Steam is running but its main page (SharedJSContext) isn't there yet")


class Socket:
    """Just enough of a WebSocket client for the DevTools protocol."""

    def __init__(self, url):
        rest = url.split("://", 1)[1]
        hostport, path = rest.split("/", 1)
        host, port = hostport.rsplit(":", 1)
        self.s = socket.create_connection((host, int(port)), timeout=20)
        key = base64.b64encode(os.urandom(16)).decode()
        req = ("GET /%s HTTP/1.1\r\nHost: %s\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
               "Sec-WebSocket-Key: %s\r\nSec-WebSocket-Version: 13\r\n\r\n") % (path, hostport, key)
        self.s.sendall(req.encode())
        head = b""
        while b"\r\n\r\n" not in head:
            chunk = self.s.recv(1)
            if not chunk:
                raise Unreachable("Steam closed the connection")
            head += chunk
        if b" 101 " not in head.split(b"\r\n", 1)[0]:
            raise Unreachable("Steam refused the connection: %r" % head[:80])

    def exactly(self, n):
        b = b""
        while len(b) < n:
            chunk = self.s.recv(n - len(b))
            if not chunk:
                raise Unreachable("Steam closed the connection")
            b += chunk
        return b

    def send(self, text, opcode=1):
        data = text.encode() if isinstance(text, str) else text
        n = len(data)
        head = bytes([0x80 | opcode])
        if n < 126:
            head += bytes([0x80 | n])
        elif n < 65536:
            head += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            head += bytes([0x80 | 127]) + struct.pack(">Q", n)
        mask = os.urandom(4)
        self.s.sendall(head + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def recv(self):
        message = b""
        while True:
            b0, b1 = self.exactly(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack(">H", self.exactly(2))[0]
            elif n == 127:
                n = struct.unpack(">Q", self.exactly(8))[0]
            mask = self.exactly(4) if b1 & 0x80 else None
            data = self.exactly(n)
            if mask:
                data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))
            opcode = b0 & 0x0F
            if opcode == 9:  # ping
                self.send(data, 10)
                continue
            if opcode == 8:
                raise Unreachable("Steam closed the connection")
            message += data
            if b0 & 0x80:
                return message.decode(errors="replace")


def evaluate(expression):
    ws = Socket(js_context())
    ws.send(json.dumps({"id": 1, "method": "Runtime.evaluate",
                        "params": {"expression": expression, "awaitPromise": True, "returnByValue": True}}))
    while True:
        msg = json.loads(ws.recv())
        if msg.get("id") != 1:
            continue
        res = msg.get("result", {})
        if "exceptionDetails" in res:
            raise RuntimeError(res["exceptionDetails"].get("exception", {}).get("description", "a JavaScript error"))
        return res.get("result", {}).get("value")


def main(argv):
    if len(argv) >= 5 and argv[1] == "add":
        name, exe, start = (json.dumps(a) for a in argv[2:5])
        appid = evaluate("""(async()=>{
          const name=%s, exe=%s, dir=%s;
          const quoted = '"' + exe + '"';
          const shortcuts=[...appStore.allApps].filter(a=>a.app_type===1073741824);
          let have = shortcuts.find(a=>a.display_name===name);
          let id = have ? have.appid : await SteamClient.Apps.AddShortcut(name, exe, dir, '');
          SteamClient.Apps.SetShortcutName(id, name);
          SteamClient.Apps.SetShortcutExe(id, quoted);
          SteamClient.Apps.SetShortcutStartDir(id, '"' + dir + '"');
          SteamClient.Apps.SetShortcutLaunchOptions(id, '');
          return id;
        })()""" % (name, exe, start))
        print(appid)
        return 0
    if len(argv) >= 4 and argv[1] == "resolution":
        evaluate("SteamClient.Apps.SetAppResolutionOverride(%d, %s)" % (int(argv[2]), json.dumps(argv[3])))
        return 0
    if len(argv) >= 5 and argv[1] == "art":
        appid, icon, folder = int(argv[2]), argv[3], argv[4]
        evaluate("SteamClient.Apps.SetShortcutIcon(%d, %s)" % (appid, json.dumps(icon)))
        for kind, name in ART:
            path = os.path.join(folder, name)
            if os.path.isfile(path):
                with open(path, "rb") as f:
                    data = base64.b64encode(f.read()).decode()
                evaluate("SteamClient.Apps.SetCustomArtworkForApp(%d, '%s', 'png', %d)" % (appid, data, kind))
        return 0
    if len(argv) >= 3 and argv[1] == "remove":
        name = json.dumps(argv[2])
        evaluate("""(async()=>{
          const s=[...appStore.allApps].filter(a=>a.app_type===1073741824 && a.display_name===%s);
          for (const a of s) {
            for (const k of [0, 1, 2, 3]) await SteamClient.Apps.ClearCustomArtworkForApp(a.appid, k);
            SteamClient.Apps.RemoveShortcut(a.appid);
          }
          return s.length;
        })()""" % name)
        return 0
    print(__doc__)
    return 1


if __name__ == "__main__":
    try:
        sys.exit(main(sys.argv))
    except Unreachable as e:
        print(e, file=sys.stderr)
        sys.exit(2)
    except Exception as e:  # anything else Steam says no to
        print("Steam said no: %s" % e, file=sys.stderr)
        sys.exit(3)
