#!/usr/bin/env python3
"""Run a real Snapserver with meta_music_assistant.py against a fake Music Assistant.

Usage: python3 test/music_assistant_integration_test.py /path/to/snapserver
"""

import base64
import hashlib
import http.client
import json
import os
from pathlib import Path
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time

PLUGIN_DIR = Path(__file__).resolve().parent.parent / "server/etc/plug-ins"
QUEUE = {
    "queue_id": "ma_kitchen-1", "display_name": "Kitchen", "state": "playing", "repeat_mode": "off",
    "shuffle_enabled": False, "current_index": 0, "elapsed_time": 5, "next_item": {"name": "Next"},
    "current_item": {"queue_item_id": "1", "name": "Title", "duration": 100, "image": {"proxy_id": "cover"},
                     "media_item": {"uri": "library://track/1", "name": "Title", "artists": [{"name": "Artist"}]}}}


class FakeMusicAssistant(threading.Thread):
    """Just enough of a websocket server for small, unfragmented text messages"""

    def __init__(self):
        super().__init__(daemon=True)
        self.listener = socket.create_server(("127.0.0.1", 0))
        self.port = self.listener.getsockname()[1]
        self.commands = queue.Queue()

    @staticmethod
    def send(connection, message):
        data = json.dumps(message).encode()
        header = bytes([0x81, len(data)]) if len(data) < 126 else bytes(
            [0x81, 126]) + len(data).to_bytes(2, "big")
        connection.sendall(header + data)

    def run(self):
        while True:
            connection, _ = self.listener.accept()
            threading.Thread(target=self.handle, args=(
                connection,), daemon=True).start()

    def handle(self, connection):
        with connection, connection.makefile("rb") as stream:
            key = ""
            while (line := stream.readline().strip()):
                if line.lower().startswith(b"sec-websocket-key:"):
                    key = line.split(b":", 1)[1].strip().decode()
            accept = base64.b64encode(hashlib.sha1(
                (key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            connection.sendall(("HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                f"Sec-WebSocket-Accept: {accept}\r\n\r\n").encode())
            self.send(connection, {"server_version": "test"})
            while len(header := stream.read(2)) == 2:
                length = header[1] & 0x7f
                if length == 126:
                    length = int.from_bytes(stream.read(2), "big")
                mask = stream.read(4)
                data = bytes(byte ^ mask[i % 4]
                             for i, byte in enumerate(stream.read(length)))
                if header[0] & 0x0f != 1:
                    continue
                request = json.loads(data)
                self.commands.put((request["command"], request["args"]))
                result = [QUEUE] if request["command"] == "player_queues/all" else None
                self.send(connection, {
                          "message_id": request["message_id"], "result": result})


def free_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def run(binary):
    music_assistant = FakeMusicAssistant()
    music_assistant.start()
    with tempfile.TemporaryDirectory(prefix="snapcast-ma-") as directory:
        root = Path(directory)
        port = free_port()
        (root / "ma.conf").write_text(
            f"[music_assistant]\nurl = http://127.0.0.1:{music_assistant.port}\ntoken = secret\n")
        (root / "server.conf").write_text(f"""[server]
datadir = {root}
mdns_enabled = false
[http]
bind_to_address = 127.0.0.1
port = {port}
[tcp-control]
enabled = false
[tcp-streaming]
enabled = false
[stream]
plugin_dir = {PLUGIN_DIR}
rpc_controlscript = Music Assistant - |meta_music_assistant.py
source = tcp://127.0.0.1:{free_port()}?name=base&codec=pcm
""")

        def rpc(method, params=None):
            connection = http.client.HTTPConnection(
                "127.0.0.1", port, timeout=3)
            try:
                connection.request("POST", "/jsonrpc", json.dumps(
                    {"id": 1, "jsonrpc": "2.0", "method": method, "params": params or {}}))
                response = json.loads(connection.getresponse().read())
                assert "error" not in response, response
                return response["result"]
            finally:
                connection.close()

        def add(name):
            rpc("Stream.AddStream", {
                "streamUri": f"tcp://127.0.0.1:{free_port()}?codec=pcm&name={name}"})

        def stream(name):
            streams = rpc("Server.GetStatus")["server"]["streams"]
            return next(stream for stream in streams if stream["id"] == name)

        def wait_for(condition):
            deadline = time.monotonic() + 15
            while not condition():
                assert time.monotonic() < deadline, "Timeout"
                time.sleep(0.05)

        def server_started():
            try:
                return rpc("Server.GetStatus")
            except OSError:
                return False

        env = dict(os.environ, SNAPCAST_MUSIC_ASSISTANT_CONFIG=str(
            root / "ma.conf"))
        with (root / "server.log").open("w+") as log:
            process = subprocess.Popen([str(binary), "--config", str(root / "server.conf")],
                                       env=env, stdout=log, stderr=subprocess.STDOUT)
            try:
                wait_for(server_started)
                name = "Music Assistant - makitchen1"
                add("Other")
                add(name)
                wait_for(lambda: stream(name)[
                         "properties"].get("canControl"))
                metadata = stream(name)["properties"]["metadata"]
                assert metadata["title"] == "Title", metadata
                assert metadata["artist"] == ["Artist"], metadata
                assert metadata["artUrl"] == "http://127.0.0.1:8097/imageproxy/cover?size=512", metadata
                assert "controlscript" not in stream("Other")["uri"]["query"]

                rpc("Stream.Control", {"id": name, "command": "next"})
                commands = []
                while not commands or commands[-1][0] != "player_queues/next":
                    commands.append(music_assistant.commands.get(timeout=5))
                assert commands[0] == ("auth", {"token": "secret"}), commands
                assert commands[-1][1] == {"queue_id": "ma_kitchen-1"}, commands

                rpc("Stream.RemoveStream", {"id": name})
                assert process.poll() is None
                process.terminate()
                process.wait(timeout=10)
                log.seek(0)
                assert "secret" not in log.read(), "The token must not be logged"
                print("PASS: metadata, control and removal")
            except BaseException:
                log.seek(0)
                print(log.read()[-20000:], file=sys.stderr)
                raise
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait()


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
