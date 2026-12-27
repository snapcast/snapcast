#!/usr/bin/env python3
"""Rename streams through a local server's real JSON-RPC endpoint.

Usage: python3 test/stream_name_test.py /path/to/snapserver
"""

import http.client
import json
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time


def free_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def run(binary):
    with tempfile.TemporaryDirectory(prefix="snapcast-name-") as directory:
        root = Path(directory)
        port = free_port()
        config = root / "server.conf"
        config.write_text(f"""[server]
threads = 4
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
source = tcp://127.0.0.1:{free_port()}?name=base&codec=pcm
""")

        def rpc(method, params=None):
            connection = http.client.HTTPConnection("127.0.0.1", port, timeout=3)
            try:
                connection.request("POST", "/jsonrpc", json.dumps({
                    "id": 1, "jsonrpc": "2.0", "method": method,
                    "params": params or {},
                }), {"Content-Type": "application/json"})
                response = json.loads(connection.getresponse().read())
                if "error" in response:
                    raise AssertionError(response)
                return response["result"]
            finally:
                connection.close()

        def add(name):
            audio_port = free_port()
            rpc("Stream.AddStream", {"streamUri":
                f"tcp://127.0.0.1:{audio_port}?name={name}&codec=flac&sampleformat=48000:16:2"})
            return audio_port

        def query(name):
            for stream in rpc("Server.GetStatus")["server"]["streams"]:
                if stream["id"] == name:
                    return stream["uri"]["query"]
            raise AssertionError(f"Stream {name} not found")

        def start():
            process = subprocess.Popen([str(binary), "--config", str(config)],
                                       stdout=log, stderr=subprocess.STDOUT)
            deadline = time.monotonic() + 10
            while True:
                try:
                    rpc("Server.GetStatus")
                    return process
                except OSError:
                    if process.poll() is not None or time.monotonic() > deadline:
                        process.kill()
                        raise
                    time.sleep(0.05)

        def stop(process):
            process.terminate()
            assert process.wait(timeout=10) == 0

        with (root / "server.log").open("w+") as log:
            process = None
            try:
                process = start()
                add("player")
                assert "display_name" not in query("player")
                assert rpc("Stream.SetName", {"id": "player", "name": " Kitchen "}) == {"name": "Kitchen"}
                assert query("player")["display_name"] == "Kitchen"
                assert query("player")["name"] == "player"

                # An empty name restores the default
                add("other")
                rpc("Stream.SetName", {"id": "other", "name": "Temporary"})
                rpc("Stream.SetName", {"id": "other", "name": ""})
                assert "display_name" not in query("other")

                # The name is kept if the stream is removed and added again
                rpc("Stream.RemoveStream", {"id": "player"})
                add("player")
                assert query("player")["display_name"] == "Kitchen"

                # The name is kept if the server is restarted
                rpc("Stream.SetName", {"id": "base", "name": "Line-in"})
                stop(process)
                process = start()
                assert query("base")["display_name"] == "Line-in"
                stop(process)
            except Exception:
                log.seek(0)
                print(log.read(), file=sys.stderr)
                raise
            finally:
                if process is not None and process.poll() is None:
                    process.kill()
                    process.wait(timeout=10)
            print("PASS: rename, restore, re-add and restart")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
