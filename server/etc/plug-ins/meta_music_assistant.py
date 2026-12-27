#!/usr/bin/env python3
# -*- coding: utf-8 -*-
#
# This file is part of snapcast
# Copyright (C) 2014-2025  Johannes Pohl
#
# This program is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
# GNU General Public License for more details.
#
# You should have received a copy of the GNU General Public License
# along with this program.  If not, see <http://www.gnu.org/licenses/>.

# Shows title, cover and position of Music Assistant streams and forwards control
# commands to Music Assistant. Used if Music Assistant plays on an external Snapserver,
# see doc/player_setup.md#music-assistant
#
# Only needs the Python standard library

import base64
import configparser
import hashlib
import json
import logging
import os
import re
import select
import socket
import ssl
import sys
import threading
import time
from urllib.parse import urlsplit

__version__ = "@version@"
__git_version__ = "@gitversion@"

# The access token is only ever sent to the URL from this file. Neither of them can be set with
# command line parameters, because these can be chosen by everyone with access to the control port.
CONFIG_FILE = "/etc/snapserver-music-assistant.conf"
CONFIG_ENV = "SNAPCAST_MUSIC_ASSISTANT_CONFIG"

STREAM_PREFIX = "Music Assistant - "
ANNOUNCEMENT_POSTFIX = " (announcement)"
GROUP_POSTFIX = " (group)"
# Port of the Music Assistant stream server, it also serves the covers
STREAM_SERVER_PORT = 8097
RETRY_INTERVAL = 5
QUEUE_RETRY_INTERVAL = 10
# Report the position if it differs from the expected one by more than this [s]
POSITION_TOLERANCE = 2.0

LOOP_STATUS = {"off": "none", "one": "track", "all": "playlist"}
REPEAT_MODE = {value: key for key, value in LOOP_STATUS.items()}
PLAYBACK_STATUS = {"playing": "playing", "paused": "paused"}

logger = logging.getLogger("meta_music_assistant")
logger.propagate = False
log_handler = logging.StreamHandler()
log_handler.setFormatter(logging.Formatter(
    "%(asctime)s %(levelname)s: %(message)s"))
logger.addHandler(log_handler)
logger.setLevel(logging.INFO)

send_lock = threading.Lock()


def send(msg):
    with send_lock:
        sys.stdout.write(json.dumps(msg) + "\n")
        sys.stdout.flush()


def safe_name(name):
    """Music Assistant removes these characters from the queue id for the name of the stream"""
    return re.sub(r"[^a-zA-Z0-9 ]", "", name.strip())


def queue_key(stream):
    """Returns the part of the stream name that names the queue, None if there is none"""
    if not stream.startswith(STREAM_PREFIX) or stream.endswith(ANNOUNCEMENT_POSTFIX):
        return None
    key = stream[len(STREAM_PREFIX):]
    if key.endswith(GROUP_POSTFIX):
        key = key[:-len(GROUP_POSTFIX)]
    return key or None


def internal_queue_id(key):
    """Newer versions use an internal queue id "mq_<16 hex digits>" for the stream name"""
    match = re.fullmatch(r"mq([0-9a-f]{16})", key)
    return f"mq_{match.group(1)}" if match else None


def find_queue(queues, key):
    """Returns the queue for the key from the stream name"""
    # Live sources have six hex digits appended
    for candidate in [key, re.sub(r"[0-9a-f]{6}$", "", key)]:
        matches = [queue for queue in queues if candidate and safe_name(
            queue["queue_id"]) == candidate]
        if len(matches) == 1:
            return matches[0]
    return None


def websocket_url(url):
    parts = urlsplit(url if "://" in url else f"http://{url}")
    schemes = {"http": "ws", "ws": "ws", "https": "wss", "wss": "wss"}
    if parts.scheme not in schemes or not parts.hostname:
        raise ValueError(f'Invalid url: "{url}"')
    return f"{schemes[parts.scheme]}://{parts.netloc}{parts.path.rstrip('/')}/ws"


def default_image_url(url):
    host = urlsplit(websocket_url(url)).hostname
    if ":" in host:
        host = f"[{host}]"
    return f"http://{host}:{STREAM_SERVER_PORT}"


def create_properties(queue, image_url):
    """Create the Snapcast properties from a Music Assistant queue"""
    item = queue.get("current_item") or {}
    media_item = item.get("media_item") or {}
    # what a radio station is playing
    live = (item.get("streamdetails") or {}).get("stream_metadata") or {}

    duration = live.get("duration") if live else item.get("duration")
    metadata = {
        "trackId": media_item.get("uri") or item.get("queue_item_id"),
        "title": live.get("title") or media_item.get("name") or item.get("name"),
        "duration": duration,
    }
    album = media_item.get("album") or {}
    if live:
        metadata["artist"] = [live["artist"]] if live.get("artist") else None
        metadata["album"] = live.get("album") or media_item.get("name")
    else:
        metadata["artist"] = [artist["name"] for artist in
                              media_item.get("artists") or [] if artist.get("name")]
        metadata["album"] = album.get("name")

    image = item.get("image") or {}
    if live.get("image_url"):
        metadata["artUrl"] = live["image_url"]
    elif image.get("proxy_id"):
        metadata["artUrl"] = f"{image_url}/imageproxy/{image['proxy_id']}?size=512"
    elif image.get("remotely_accessible"):
        metadata["artUrl"] = image.get("path")

    if shown_as := (item.get("extra_attributes") or {}).get("shown_as"):
        # Music Assistant hides the real title
        metadata = {"title": shown_as, "trackId": item.get("queue_item_id")}

    return {
        "playbackStatus": PLAYBACK_STATUS.get(queue.get("state"), "stopped"),
        "loopStatus": LOOP_STATUS.get(queue.get("repeat_mode"), "none"),
        "shuffle": bool(queue.get("shuffle_enabled")),
        "position": float(queue.get("elapsed_time") or 0),
        "rate": 1.0,
        "canGoNext": queue.get("next_item") is not None,
        "canGoPrevious": (queue.get("current_index") or 0) > 0,
        "canPlay": bool(item),
        "canPause": bool(item),
        "canSeek": bool(item.get("duration")),
        "canControl": True,
        "metadata": {key: value for key, value in metadata.items() if value},
    }


class WebSocket:
    """Minimal websocket client (RFC 6455) for text messages"""

    CONNECT_TIMEOUT = 10
    # Send a ping if nothing was received for this time, and wait this time for an answer [s]
    PING_INTERVAL = 30
    PING_TIMEOUT = 10
    MAX_MESSAGE_SIZE = 64 * 1024 * 1024

    TEXT, BINARY, CLOSE, PING, PONG = 0x1, 0x2, 0x8, 0x9, 0xA

    def __init__(self, url, ca_file=None):
        parts = urlsplit(url)
        secure = parts.scheme == "wss"
        self._buffer = b""
        self._ping_sent = False
        # Requests are sent by other threads than the receiving one, TLS connections can't do both at the same time
        self._lock = threading.Lock()
        self._send_lock = threading.Lock()
        self._socket = socket.create_connection(
            (parts.hostname, parts.port or (443 if secure else 80)), timeout=self.CONNECT_TIMEOUT)
        try:
            if secure:
                # Certificates are always verified, a private CA must be configured
                context = ssl.create_default_context(cafile=ca_file)
                self._socket = context.wrap_socket(
                    self._socket, server_hostname=parts.hostname)
            self._handshake(parts)
        except BaseException:
            self._socket.close()
            raise

    def _handshake(self, parts):
        key = base64.b64encode(os.urandom(16)).decode()
        self._socket.sendall((f"GET {parts.path or '/'} HTTP/1.1\r\nHost: {parts.netloc.rpartition('@')[2]}\r\n"
                              "Upgrade: websocket\r\nConnection: Upgrade\r\n"
                              f"Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n").encode())
        self._socket.setblocking(False)
        self._ping_sent = True  # no ping during the handshake
        while b"\r\n\r\n" not in self._buffer:
            if len(self._buffer) > 65536:
                raise ConnectionError("Invalid handshake")
            self._read()
        response, self._buffer = self._buffer.split(b"\r\n\r\n", 1)
        lines = response.decode("latin-1").split("\r\n")
        if lines[0].split(" ")[1:2] != ["101"]:
            raise ConnectionError(f'Handshake failed: "{lines[0]}"')
        headers = {name.strip().lower(): value.strip()
                   for name, _, value in (line.partition(":") for line in lines[1:])}
        accept = base64.b64encode(hashlib.sha1(
            (key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
        if headers.get("sec-websocket-accept") != accept:
            raise ConnectionError("Handshake failed: not a websocket server")

    def _read(self):
        """Append received data to the buffer, checks if the connection is still alive"""
        while True:
            try:
                with self._lock:
                    data = self._socket.recv(65536)
            except (ssl.SSLWantReadError, ssl.SSLWantWriteError, BlockingIOError):
                timeout = self.PING_TIMEOUT if self._ping_sent else self.PING_INTERVAL
                if not select.select([self._socket], [], [], timeout)[0]:
                    if self._ping_sent:
                        raise TimeoutError("No response") from None
                    self._send_frame(self.PING, b"")
                    self._ping_sent = True
                continue
            if not data:
                raise ConnectionError("Connection lost")
            self._ping_sent = False
            self._buffer += data
            return

    def _take(self, size):
        chunks = []
        while size > len(self._buffer):
            # Don't concatenate large messages again and again
            size -= len(self._buffer)
            chunks.append(self._buffer)
            self._buffer = b""
            self._read()
        chunks.append(self._buffer[:size])
        self._buffer = self._buffer[size:]
        return b"".join(chunks)

    def _send_frame(self, opcode, payload):
        size = len(payload)
        if size < 126:
            header = bytes([0x80 | opcode, 0x80 | size])
        elif size < 65536:
            header = bytes([0x80 | opcode, 0x80 | 126]) + \
                size.to_bytes(2, "big")
        else:
            header = bytes([0x80 | opcode, 0x80 | 127]) + \
                size.to_bytes(8, "big")
        mask = os.urandom(4)
        data = header + mask + bytes(byte ^ mask[i % 4]
                                     for i, byte in enumerate(payload))
        with self._send_lock:
            while data:
                try:
                    with self._lock:
                        sent = self._socket.send(data)
                    data = data[sent:]
                except (ssl.SSLWantReadError, ssl.SSLWantWriteError, BlockingIOError):
                    if not select.select([], [self._socket], [], self.PING_TIMEOUT)[1]:
                        raise TimeoutError("Failed to send") from None

    def send(self, text):
        self._send_frame(self.TEXT, text.encode())

    def receive(self):
        """Returns the next message, None if the server closed the connection"""
        message = b""
        while True:
            first, second = self._take(2)
            opcode = first & 0x0F
            size = second & 0x7F
            if first & 0x70 or second & 0x80:
                raise ConnectionError("Invalid frame")
            if size == 126:
                size = int.from_bytes(self._take(2), "big")
            elif size == 127:
                size = int.from_bytes(self._take(8), "big")
            if len(message) + size > self.MAX_MESSAGE_SIZE:
                raise ConnectionError("Message too large")
            payload = self._take(size)
            if opcode == self.CLOSE:
                self._send_frame(self.CLOSE, payload[:2])
                return None
            if opcode == self.PING:
                self._send_frame(self.PONG, payload)
            elif opcode in (0, self.TEXT, self.BINARY):
                message += payload
                if first & 0x80:
                    return message.decode()

    def close(self):
        self._socket.close()


class MusicAssistant:
    """Connection to the websocket API of Music Assistant"""

    def __init__(self, stream, url, token, image_url=None, ca_file=None):
        self._key = queue_key(stream)
        self._url = websocket_url(url)
        self._token = token
        self._ca_file = ca_file
        self._image_url = (image_url or default_image_url(url)).rstrip("/")
        self._lock = threading.RLock()
        self._callbacks = {}
        self._message_id = 0
        self._queue_id = None
        self._properties = None
        self._position_time = 0.0
        self._ready_sent = False
        self._search_timer = None
        self._ws = None

    def run(self):
        """Connect and reconnect forever"""
        if self._key is None:
            logger.info("This stream has no queue, nothing to do")
            return
        while True:
            try:
                self._ws = WebSocket(self._url, self._ca_file)
                try:
                    while (message := self._ws.receive()) is not None:
                        self.on_message(message)
                    logger.info("Connection closed")
                finally:
                    self._ws.close()
            except (OSError, ValueError) as e:
                logger.error(f"Connection error: {e}")
            self.reset()
            time.sleep(RETRY_INTERVAL)

    def reset(self):
        with self._lock:
            self._callbacks.clear()
            self._queue_id = None
            if self._search_timer:
                self._search_timer.cancel()
                self._search_timer = None
            was_connected = self._properties is not None
            self._properties = None
        if was_connected:
            # Don't offer controls that don't work
            send({"jsonrpc": "2.0", "method": "Plugin.Stream.Player.Properties",
                  "params": self.properties()})

    def properties(self):
        with self._lock:
            if self._properties is None:
                return {"playbackStatus": "stopped", "canGoNext": False, "canGoPrevious": False, "canPlay": False,
                        "canPause": False, "canSeek": False, "canControl": False, "metadata": {}}
            return dict(self._properties, position=self.position())

    def position(self):
        position = self._properties["position"]
        if self._properties["playbackStatus"] == "playing":
            position += time.monotonic() - self._position_time
        return position

    def request(self, command, callback=None, **args):
        with self._lock:
            self._message_id += 1
            message_id = str(self._message_id)
            self._callbacks[message_id] = (command, callback)
        self._ws.send(json.dumps(
            {"message_id": message_id, "command": command, "args": args}))

    # Websocket events

    def on_message(self, message):
        try:
            self.handle_message(json.loads(message))
        except Exception as e:
            logger.error(f"Failed to handle message: {type(e).__name__}: {e}")

    def handle_message(self, msg):
        if "server_version" in msg:
            logger.info(
                f'Connected to Music Assistant {msg["server_version"]}')
            self.request("auth", self.on_authenticated, token=self._token)
        elif "event" in msg:
            self.handle_event(msg)
        elif "message_id" in msg:
            with self._lock:
                command, callback = self._callbacks.get(
                    str(msg["message_id"]), (None, None))
                if not msg.get("partial"):
                    self._callbacks.pop(str(msg["message_id"]), None)
            if "error_code" in msg:
                logger.error(f'"{command}" failed: {msg.get("details")}')
                if command == "auth":
                    self._ws.close()
                elif command == "player_queues/get":
                    self.request("player_queues/all", self.on_queues)
            elif callback:
                callback(msg.get("result"))

    def handle_event(self, msg):
        if self._queue_id is None:
            if msg["event"] in ("queue_added", "queue_updated"):
                self.search_queue()
        elif msg.get("object_id") == self._queue_id:
            if msg["event"] == "queue_updated" and msg.get("data"):
                self.update(msg["data"])
            elif msg["event"] == "queue_time_updated" and isinstance(msg.get("data"), (int, float)):
                self.update_position(float(msg["data"]))

    def on_authenticated(self, _):
        self.search_queue()

    def search_queue(self):
        with self._lock:
            if self._search_timer:
                # Already searching
                return
            self._search_timer = threading.Timer(
                QUEUE_RETRY_INTERVAL, self.on_search_timeout)
            self._search_timer.daemon = True
            self._search_timer.start()
        if queue_id := internal_queue_id(self._key):
            self.request("player_queues/get", self.on_queue, queue_id=queue_id)
        else:
            self.request("player_queues/all", self.on_queues)

    def on_search_timeout(self):
        with self._lock:
            self._search_timer = None
            if self._queue_id is not None:
                return
        try:
            self.search_queue()
        except Exception as e:
            logger.error(f"Failed to search the queue: {e}")

    def on_queue(self, queue):
        if queue:
            self.on_found(queue)
        else:
            self.request("player_queues/all", self.on_queues)

    def on_queues(self, queues):
        queue = find_queue(queues or [], self._key)
        if queue:
            self.on_found(queue)
        else:
            logger.info(f'No queue found for "{self._key}", trying again')

    def on_found(self, queue):
        logger.info(f'Using queue "{queue.get("display_name")}"')
        with self._lock:
            # This is the id used by the API, it can differ from the internal one
            self._queue_id = queue["queue_id"]
            if self._search_timer:
                self._search_timer.cancel()
                self._search_timer = None
        self.update(queue)
        if not self._ready_sent:
            self._ready_sent = True
            send({"jsonrpc": "2.0", "method": "Plugin.Stream.Ready"})

    def update(self, queue):
        with self._lock:
            self._properties = create_properties(queue, self._image_url)
            self._position_time = time.monotonic()
        self.send_properties()

    def update_position(self, position):
        with self._lock:
            if self._properties is None:
                return
            difference = abs(position - self.position())
            self._properties["position"] = position
            self._position_time = time.monotonic()
        if difference > POSITION_TOLERANCE:
            self.send_properties()

    def send_properties(self):
        send({"jsonrpc": "2.0", "method": "Plugin.Stream.Player.Properties",
              "params": self.properties()})

    # Snapcast requests

    def control(self, command, params):
        simple_commands = {"next": "next", "previous": "previous", "play": "play",
                           "pause": "pause", "playPause": "play_pause", "stop": "stop"}
        if command in simple_commands:
            self.queue_command(simple_commands[command])
        elif command == "setPosition":
            self.queue_command("seek", position=max(
                0, round(float(params["position"]))))
        elif command == "seek":
            self.queue_command("skip", seconds=round(float(params["offset"])))
        else:
            raise ValueError(f"Unknown command: {command}")

    def set_property(self, params):
        if "shuffle" in params:
            self.queue_command(
                "shuffle", shuffle_enabled=bool(params["shuffle"]))
        if "loopStatus" in params:
            self.queue_command(
                "repeat", repeat_mode=REPEAT_MODE[params["loopStatus"]])

    def queue_command(self, command, **args):
        if self._queue_id is None:
            raise ConnectionError("Not connected to Music Assistant")
        self.request(f"player_queues/{command}",
                     queue_id=self._queue_id, **args)

    def handle_request(self, line):
        request_id = None
        try:
            request = json.loads(line)
            request_id = request["id"]
            params = request.get("params") or {}
            interface, command = request["method"].rsplit(".", 1)
            result = "ok"
            if interface != "Plugin.Stream.Player" or command not in ("Control", "SetProperty", "GetProperties"):
                send({"jsonrpc": "2.0", "id": request_id, "error": {
                     "code": -32601, "message": "Method not found"}})
                return
            if command == "Control":
                self.control(params["command"], params.get("params") or {})
            elif command == "SetProperty":
                self.set_property(params)
            else:
                result = self.properties()
            send({"jsonrpc": "2.0", "id": request_id, "result": result})
        except Exception as e:
            logger.error(f"Request failed: {type(e).__name__}: {e}")
            send({"jsonrpc": "2.0", "id": request_id, "error": {
                 "code": -32603, "message": "Internal error", "data": str(e)}})


def main():
    stream = next((arg.split("=", 1)[1] for arg in sys.argv[1:]
                   if arg.startswith("--stream=")), "")

    filename = os.environ.get(CONFIG_ENV, CONFIG_FILE)
    config = configparser.ConfigParser(interpolation=None)
    try:
        with open(filename, encoding="utf-8") as file:
            config.read_file(file)
        section = config["music_assistant"]
        ca_file = section.get("ca_file")
        if ca_file:
            with open(ca_file, encoding="utf-8"):
                pass  # report a missing file at startup
        music_assistant = MusicAssistant(
            stream, section["url"], section["token"], section.get("image_url"), ca_file)
    except (OSError, KeyError, ValueError, configparser.Error) as e:
        # Don't print the exception text of the parser, it might contain the token
        reason = e if isinstance(e, OSError) else type(e).__name__
        logger.error(f'Failed to read "{filename}": {reason}')
        sys.exit(1)

    threading.Thread(target=music_assistant.run, daemon=True).start()
    # The server closes stdin when the stream is removed
    for line in sys.stdin:
        if line.strip():
            music_assistant.handle_request(line)


if __name__ == "__main__":
    main()
