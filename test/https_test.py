#!/usr/bin/env python3
"""Test HTTPS of a real Snapserver with a created and with configured certificates.

Usage: python3 test/https_test.py /path/to/snapserver
Requires the openssl command line tool.
"""

import http.client
import json
from pathlib import Path
import socket
import ssl
import subprocess
import sys
import tempfile
import time


def free_port():
    with socket.socket() as reservation:
        reservation.bind(("127.0.0.1", 0))
        return reservation.getsockname()[1]


def openssl(*args):
    subprocess.run(["openssl", *map(str, args)], check=True,
                   capture_output=True, timeout=60)


class Server:
    """Snapserver with the given lines in the section [ssl]"""

    def __init__(self, binary, root, ssl_config):
        self.port = free_port()
        self.log_file = root / "server.log"
        config = root / "server.conf"
        config.write_text(f"""[server]
datadir = {root / "data"}
mdns_enabled = false
[http]
enabled = false
ssl_enabled = true
ssl_bind_to_address = 127.0.0.1
ssl_port = {self.port}
[ssl]
{ssl_config}
[tcp-control]
enabled = false
[tcp-streaming]
enabled = false
[stream]
source = tcp://127.0.0.1:{free_port()}?name=base&codec=pcm
""")
        self.command = [str(binary), "--config", str(config)]
        self.process = None

    def __enter__(self):
        with self.log_file.open("w") as log:
            self.process = subprocess.Popen(
                self.command, stdout=log, stderr=subprocess.STDOUT)
        deadline = time.monotonic() + 15
        while True:
            try:
                socket.create_connection(
                    ("127.0.0.1", self.port), timeout=1).close()
                return self
            except OSError:
                if self.process.poll() is not None or time.monotonic() > deadline:
                    self.__exit__(None, None, None)
                    raise AssertionError(self.log()) from None
                time.sleep(0.05)

    def __exit__(self, *_):
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(timeout=10)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()

    def log(self):
        return self.log_file.read_text(errors="replace")

    def request(self, ca_file=None, host="127.0.0.1", client_cert=None):
        """Request with verification of the certificate and host name"""
        context = ssl.create_default_context(cafile=ca_file)
        if client_cert:
            context.load_cert_chain(*client_cert)
        with socket.create_connection(("127.0.0.1", self.port), timeout=5) as raw:
            with context.wrap_socket(raw, server_hostname=host) as connection:
                body = json.dumps(
                    {"id": 1, "jsonrpc": "2.0", "method": "Server.GetStatus"})
                connection.sendall((f"POST /jsonrpc HTTP/1.1\r\nHost: {host}\r\nContent-Type: application/json\r\n"
                                    f"Content-Length: {len(body)}\r\nConnection: close\r\n\r\n{body}").encode())
                response = http.client.HTTPResponse(connection)
                response.begin()
                assert "result" in json.loads(response.read())


def expect_ssl_error(function, *args, **kwargs):
    try:
        function(*args, **kwargs)
    except (ssl.SSLError, ConnectionError, http.client.HTTPException):
        return
    raise AssertionError("The connection must fail")


def run(binary):
    with tempfile.TemporaryDirectory(prefix="snapcast-https-") as directory:
        root = Path(directory)
        certificate = root / "data/certs/snapserver.crt"
        key = root / "data/certs/snapserver.key"

        # Without a certificate and without permission to create one
        server = Server(binary, root, "")
        result = subprocess.run(server.command, capture_output=True,
                                text=True, errors="replace", timeout=30)
        assert result.returncode != 0
        assert "create_certificate" in result.stdout + result.stderr, result
        assert not certificate.exists()

        created = "create_certificate = true\ncertificate_name = music.example\n"
        with Server(binary, root, created) as server:
            server.request(certificate)
            server.request(certificate, host="localhost")
            server.request(certificate, host="music.example")
            expect_ssl_error(server.request, certificate, host="other.example")
            expect_ssl_error(server.request)
        assert key.stat().st_mode & 0o077 == 0, oct(key.stat().st_mode)
        assert "fingerprint" in server.log(), server.log()
        content = certificate.read_bytes()
        with Server(binary, root, created) as server:
            server.request(certificate)
        assert certificate.read_bytes() == content, "The certificate must be kept"

        # Own certificate with encrypted key, takes precedence over the created one
        own, own_key = root / "own.crt", root / "own.key"
        openssl("req", "-x509", "-newkey", "rsa:2048", "-passout", "pass:test", "-days", "2", "-subj", "/CN=own.example",
                "-addext", "subjectAltName=DNS:own.example", "-keyout", own_key, "-out", own)
        with Server(binary, root, created + f"certificate = {own}\ncertificate_key = {own_key}\nkey_password = test\n") as server:
            server.request(own, host="own.example")
            expect_ssl_error(server.request, certificate)

        # Client certificates also work with a created certificate
        client, client_key = root / "client.crt", root / "client.key"
        openssl("req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "2", "-subj", "/CN=client",
                "-keyout", client_key, "-out", client)
        with Server(binary, root, created + f"verify_clients = true\nclient_cert = {client}\n") as server:
            server.request(certificate, client_cert=(client, client_key))
            expect_ssl_error(server.request, certificate)
    print("PASS: created, own and client certificates")


if __name__ == "__main__":
    run(Path(sys.argv[1]).resolve())
