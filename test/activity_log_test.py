# SPDX-License-Identifier: GPL-3.0-or-later
# Run with python3 test/activity_log_test.py [path-to-snapserver]

from contextlib import contextmanager
import json
import pathlib
import socket
import subprocess
import struct
import sys
import tempfile
import time
import urllib.request

binary = sys.argv[1] if len(sys.argv) > 1 else "bin/snapserver"


def port():
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        return listener.getsockname()[1]


def request(method, **params):
    return dict(jsonrpc="2.0", id=method, method=method, params=params)


def post(port, message):
    headers = {
        "Content-Type": "application/json",
        "X-Forwarded-For": "203.0.113.10",
        "User-Agent": "Snapcast activity integration test",
    }
    req = urllib.request.Request(f"http://127.0.0.1:{port}/jsonrpc", json.dumps(message).encode(), headers)
    with urllib.request.urlopen(req, timeout=2) as response:
        return json.load(response)


@contextmanager
def server(directory):
    ports = set()
    while len(ports) < 3:
        ports.add(port())
    http, tcp, stream = ports
    with open(directory / "output", "w+") as log:
        proc = subprocess.Popen([
            binary, "-c", str(directory / "snapserver.conf"),
            f"--server.datadir={directory}", "--server.mdns_enabled=false",
            "--server.threads=2", "--http.bind_to_address=127.0.0.1", f"--http.port={http}",
            "--tcp-control.bind_to_address=127.0.0.1", f"--tcp-control.port={tcp}",
            "--tcp-streaming.bind_to_address=127.0.0.1", f"--tcp-streaming.port={stream}",
            f"--stream.source=pipe://{directory}/fifo?name=First&codec=pcm",
            f"--stream.source=pipe://{directory}/fifo2?name=Second&codec=pcm",
        ], stdout=log, stderr=log)
        try:
            for _ in range(60):
                try:
                    post(http, request("Server.GetStatus"))
                except OSError:
                    if proc.poll() is not None:
                        break
                    time.sleep(.05)
                else:
                    break
            else:
                raise AssertionError("server did not start")
            if proc.poll() is not None:
                log.seek(0)
                raise AssertionError(log.read())
            yield http, tcp, stream
        finally:
            if proc.poll() is None:
                proc.terminate()
            if proc.wait(timeout=5) != 0:
                log.seek(0)
                raise AssertionError(log.read())


def main():
    with tempfile.TemporaryDirectory() as tmp:
        directory = pathlib.Path(tmp)
        (directory / "snapserver.conf").touch()
        speaker = {
            "id": "speaker", "host": {}, "snapclient": {}, "lastSeen": {},
            "config": {"volume": {"percent": 100, "muted": False}},
        }
        group = {"id": "group", "name": "Living room", "muted": False, "stream_id": "First", "clients": [speaker]}
        (directory / "server.json").write_text(json.dumps({"ConfigVersion": 2, "Groups": [group]}))
        with server(directory) as (http, tcp, stream):
            def call(method, **params):
                return post(http, request(method, **params))

            assert "result" in call("Server.GetStatus")
            initial = call("Server.GetActivityLog")
            assert initial.get("result", {}).get("events") == [], initial
            volume = request("Client.SetVolume", id="speaker", volume={"percent": 48, "muted": True})
            assert "result" in post(http, volume)
            assert "result" in post(http, volume)
            assert "error" in call("Group.SetStream", id="group", stream_id="missing")
            assert "result" in call("Group.SetStream", id="group", stream_id="Second")
            with socket.create_connection(("127.0.0.1", tcp), timeout=2) as sock, sock.makefile("rwb") as control:
                def tcp_call(method, **params):
                    control.write(json.dumps(request(method, **params)).encode() + b"\n")
                    control.flush()
                    while True:
                        reply = json.loads(control.readline())
                        if reply.get("id") == method:
                            return reply

                assert "result" in tcp_call("Group.SetMute", id="group", mute=True)
            assert call("Server.GetActivityLog", limit=0)["error"]["code"] == -32602
            assert call("Server.GetActivityLog", after_id=-1)["error"]["code"] == -32602
            first_page = call("Server.GetActivityLog", limit=1)["result"]
            assert first_page["has_more"]
            first, = first_page["events"]
            assert first["method"] == "Client.SetVolume"
            assert first["target_id"] == "speaker"
            assert first["before"] == {"percent": 100, "muted": False}
            assert first["after"] == {"percent": 48, "muted": True}
            assert first["actor"]["ip"] == "127.0.0.1"
            assert first["actor"]["user_agent"] == "Snapcast activity integration test"
            assert first["actor"]["transport"] == "http"
            remaining = call("Server.GetActivityLog", after_id=first["id"])["result"]
            assert not remaining["has_more"]
            assert [e["method"] for e in remaining["events"]] == ["Group.SetStream", "Group.SetMute"]
            assert remaining["events"][0]["before"] == "First"
            assert remaining["events"][0]["after"] == "Second"
            assert remaining["events"][1]["actor"] == {"ip": "127.0.0.1", "transport": "tcp"}
            last_id = remaining["events"][-1]["id"]

            # Keep control traffic running while the history flushes to disk.
            for _ in range(50):
                call("Server.GetStatus")
                log_file = directory / "activity.json"
                if log_file.exists() and json.loads(log_file.read_text())[-1]["id"] == last_id:
                    assert log_file.stat().st_mode & 0o777 == 0o600
                    break
                time.sleep(.08)
            else:
                raise AssertionError("activity was not saved during control traffic")

        with server(directory) as (http, tcp, stream):
            persisted = post(http, request("Server.GetActivityLog"))["result"]["events"]
            assert [e["id"] for e in persisted] == [last_id - 2, last_id - 1, last_id]
            assert "result" in post(http, request("Group.SetMute", id="group", mute=False))
            newest, = post(http, request("Server.GetActivityLog", after_id=last_id))["result"]["events"]
            assert newest["id"] == last_id + 1 and newest["after"] is False
            # Report a local mixer change over the Snapclient binary connection.
            with socket.create_connection(("127.0.0.1", stream), timeout=2) as sock:
                def send_message(message_type, message):
                    payload = json.dumps(message).encode()
                    header = struct.pack("<HHHiiiiiI", message_type, 0, 0, 0, 0, 0, 0, len(payload) + 4, len(payload))
                    sock.sendall(header + payload)

                send_message(5, {
                    "ID": "speaker", "MAC": "00:11:22:33:44:55", "Instance": 1,
                    "HostName": "Kitchen", "ClientName": "Snapclient", "Arch": "arm64",
                    "OS": "Test", "Version": "0.34.0", "SnapStreamProtocolVersion": 2,
                })
                send_message(7, {"volume": 72, "muted": False})
                for _ in range(60):
                    log = post(http, request("Server.GetActivityLog", after_id=newest["id"]))["result"]
                    if log["events"]:
                        break
                    time.sleep(.05)
                reported, = log["events"]
                assert reported["method"] == "Client.ReportVolume"
                assert reported["before"] == {"percent": 48, "muted": True}
                assert reported["after"] == {"percent": 72, "muted": False}
                assert reported["actor"] == {
                    "ip": "127.0.0.1", "transport": "snapclient", "client_id": "speaker",
                }

            with socket.create_connection(("127.0.0.1", tcp), timeout=5) as sock, sock.makefile("rwb") as control:
                changes = [request("Group.SetMute", id="group", mute=i % 2 == 0) for i in range(1001)]
                control.write(json.dumps(changes).encode() + b"\n")
                control.flush()
                while True:
                    replies = json.loads(control.readline())
                    if isinstance(replies, list) and any("id" in reply for reply in replies):
                        break
                assert len(replies) == len(changes)
                assert all("result" in reply for reply in replies)

            retained = post(http, request("Server.GetActivityLog", limit=1000))["result"]
            assert len(retained["events"]) == 1000
            assert retained["oldest_id"] == reported["id"] + 2
            assert retained["latest_id"] == reported["id"] + 1001

            changes = [
                request("Client.SetName", id="speaker", name="Kitchen"),
                request("Client.SetLatency", id="speaker", latency=50),
                request("Group.SetName", id="group", name="Downstairs"),
                request("Group.SetClients", id="group", clients=[]),
                request("Server.DeleteClient", id="speaker"),
            ]
            assert all("result" in reply for reply in post(http, changes))
            events = post(http, request("Server.GetActivityLog", after_id=retained["latest_id"]))["result"]["events"]
            assert [event["method"] for event in events] == [change["method"] for change in changes]
            assert [event["after"] for event in events] == ["Kitchen", 50, "Downstairs", [], None]

    print("Snapcast activity attribution, paging, retention, and restart verified")


if __name__ == "__main__":
    main()
