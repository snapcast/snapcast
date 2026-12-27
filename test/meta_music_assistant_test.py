#!/usr/bin/env python3
"""Tests for meta_music_assistant.py, and its websocket client."""

import base64
import hashlib
import importlib.util
import json
import os
import pathlib
import shutil
import socket
import ssl
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest import mock

SCRIPT = pathlib.Path(__file__).parent.parent / \
    'server/etc/plug-ins/meta_music_assistant.py'


def load_script():
    spec = importlib.util.spec_from_file_location(
        'meta_music_assistant', SCRIPT)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    module.logger = mock.Mock()
    return module


def queue(**kwargs):
    result = {
        'queue_id': 'ma_kitchen-1', 'display_name': 'Kitchen', 'state': 'playing', 'repeat_mode': 'all',
        'shuffle_enabled': True, 'current_index': 1, 'elapsed_time': 12.5, 'next_item': {'name': 'Next'},
        'current_item': {
            'queue_item_id': 'item', 'name': 'Artist - Title', 'duration': 200,
            'image': {'path': 'x', 'proxy_id': 'abc'},
            'media_item': {'uri': 'library://track/1', 'name': 'Title', 'artists': [{'name': 'A'}, {'name': 'B'}],
                           'album': {'name': 'Album'}}}}
    result.update(kwargs)
    return result


class MusicAssistantTest(unittest.TestCase):
    def setUp(self):
        self.script = load_script()
        self.sent = []
        self.script.send = self.sent.append
        timer = mock.patch.object(self.script.threading, 'Timer')
        timer.start()
        self.addCleanup(timer.stop)

    def connect(self, stream='Music Assistant - makitchen1'):
        client = self.script.MusicAssistant(
            stream, 'http://ma.local:8095', 'secret')
        client._ws = mock.Mock()
        return client

    def requests(self, client):
        return [json.loads(call.args[0]) for call in client._ws.send.call_args_list]

    def reply(self, client, result):
        client.on_message(json.dumps(
            {'message_id': self.requests(client)[-1]['message_id'], 'result': result}))

    def connected(self):
        client = self.connect()
        client.on_message(json.dumps({'server_version': '2.11'}))
        self.reply(client, {'authenticated': True})
        self.reply(client, [queue(), queue(queue_id='other')])
        return client

    def test_queue_key(self):
        key = self.script.queue_key
        self.assertEqual(key('Music Assistant - abc'), 'abc')
        self.assertEqual(key('Music Assistant - abc (group)'), 'abc')
        self.assertIsNone(key('Music Assistant - abc (announcement)'))
        self.assertIsNone(key('Spotify'))

    def test_find_queue(self):
        queues = [{'queue_id': 'ma_kitchen-1'}, {'queue_id': 'bath'}]
        find = self.script.find_queue
        self.assertEqual(find(queues, 'makitchen1'), queues[0])
        self.assertEqual(find(queues, 'bath0a1b2c'), queues[1])
        self.assertIsNone(find(queues, 'living'))
        # never control the wrong queue
        self.assertIsNone(
            find([{'queue_id': 'a-b'}, {'queue_id': 'a_b'}], 'ab'))

    def test_urls(self):
        url = self.script.websocket_url
        self.assertEqual(url('http://ma:8095'), 'ws://ma:8095/ws')
        self.assertEqual(url('https://ma.example/sub/'),
                         'wss://ma.example/sub/ws')
        self.assertEqual(url('ma:8095'), 'ws://ma:8095/ws')
        self.assertRaises(ValueError, url, 'file:///etc/passwd')
        self.assertEqual(self.script.default_image_url(
            'http://[::1]:8095'), 'http://[::1]:8097')

    def test_login_and_properties(self):
        client = self.connected()
        requests = self.requests(client)
        self.assertEqual(requests[0]['command'], 'auth')
        self.assertEqual(requests[0]['args'], {'token': 'secret'})
        self.assertEqual(requests[1]['command'], 'player_queues/all')
        self.assertEqual([msg['method'] for msg in self.sent], [
                         'Plugin.Stream.Player.Properties', 'Plugin.Stream.Ready'])
        params = self.sent[0]['params']
        self.assertEqual(params['metadata'], {
            'trackId': 'library://track/1', 'title': 'Title', 'artist': ['A', 'B'], 'album': 'Album', 'duration': 200,
            'artUrl': 'http://ma.local:8097/imageproxy/abc?size=512'})
        self.assertEqual((params['playbackStatus'], params['loopStatus'], params['shuffle']),
                         ('playing', 'playlist', True))
        self.assertAlmostEqual(params['position'], 12.5, delta=1)
        for name in ['canGoNext', 'canGoPrevious', 'canPlay', 'canPause', 'canSeek', 'canControl']:
            self.assertIs(params[name], True)

    def test_internal_queue_id(self):
        client = self.connect('Music Assistant - mq0123456789abcdef')
        client.on_message(json.dumps({'server_version': '2.12'}))
        self.reply(client, {'authenticated': True})
        self.assertEqual(self.requests(client)[-1]['args'],
                         {'queue_id': 'mq_0123456789abcdef'})
        self.reply(client, queue())
        # further commands use the id that is known to API clients
        client.control('next', {})
        self.assertEqual(self.requests(client)[-1]['args'],
                         {'queue_id': 'ma_kitchen-1'})

    def test_events(self):
        client = self.connected()
        self.sent.clear()

        def event(name, data, object_id='ma_kitchen-1'):
            client.on_message(json.dumps(
                {'event': name, 'object_id': object_id, 'data': data}))
        event('queue_updated', queue(state='paused'), 'other')
        event('queue_time_updated', 13)
        self.assertEqual(self.sent, [])
        event('queue_time_updated', 100)
        self.assertAlmostEqual(
            self.sent[-1]['params']['position'], 100, delta=1)
        event('queue_updated', queue(state='paused'))
        self.assertEqual(self.sent[-1]['params']['playbackStatus'], 'paused')

    def test_radio(self):
        item = {'queue_item_id': 'item', 'name': 'Station', 'duration': None, 'media_item': {'uri': 'radio', 'name': 'Station'},
                'streamdetails': {'stream_metadata': {'title': 'Song', 'artist': 'Singer', 'image_url': 'http://cover'}}}
        properties = self.script.create_properties(
            queue(current_item=item), '')
        self.assertEqual(properties['metadata'], {
            'trackId': 'radio', 'title': 'Song', 'artist': ['Singer'], 'album': 'Station', 'artUrl': 'http://cover'})
        self.assertFalse(properties['canSeek'])

    def test_empty_queue_and_hidden_title(self):
        properties = self.script.create_properties(
            queue(current_item=None, next_item=None, state='idle'), '')
        self.assertEqual(properties['metadata'], {})
        self.assertEqual(properties['playbackStatus'], 'stopped')
        self.assertFalse(properties['canPlay'])
        hidden = queue()
        hidden['current_item']['extra_attributes'] = {'shown_as': 'Quiz'}
        self.assertEqual(self.script.create_properties(hidden, '')['metadata'], {
                         'title': 'Quiz', 'trackId': 'item'})

    def test_control(self):
        client = self.connected()

        def snapcast(method, params):
            client.handle_request(json.dumps(
                {'id': 7, 'jsonrpc': '2.0', 'method': f'Plugin.Stream.Player.{method}', 'params': params}))
            self.assertEqual(self.sent[-1]['id'], 7)
            request = self.requests(client)[-1]
            self.assertEqual(request['args'].pop('queue_id'), 'ma_kitchen-1')
            return request['command'], request['args']
        self.assertEqual(snapcast('Control', {'command': 'playPause'}),
                         ('player_queues/play_pause', {}))
        self.assertEqual(snapcast('Control', {'command': 'setPosition', 'params': {
                         'position': 42.4}}), ('player_queues/seek', {'position': 42}))
        self.assertEqual(snapcast('Control', {'command': 'seek', 'params': {
                         'offset': -10.0}}), ('player_queues/skip', {'seconds': -10}))
        self.assertEqual(snapcast('SetProperty', {'loopStatus': 'track'}),
                         ('player_queues/repeat', {'repeat_mode': 'one'}))
        self.assertEqual(snapcast('SetProperty', {'shuffle': False}),
                         ('player_queues/shuffle', {'shuffle_enabled': False}))

    def test_invalid_requests_and_disconnect(self):
        client = self.connected()
        for line in ['no json', '[]', '{"id": 1, "method": "Plugin.Stream.Player.Control", "params": {"command": "x"}}']:
            client.handle_request(line)
            self.assertIn('error', self.sent[-1])
        client.reset()
        self.assertFalse(self.sent[-1]['params']['canControl'])
        client.handle_request(
            '{"id": 2, "method": "Plugin.Stream.Player.Control", "params": {"command": "next"}}')
        self.assertIn('error', self.sent[-1])

    def test_ca_file(self):
        def ca_file(**kwargs):
            client = self.script.MusicAssistant(
                'Music Assistant - x', 'https://ma:8095', 'secret', **kwargs)
            with mock.patch.object(self.script, 'WebSocket', side_effect=KeyboardInterrupt) as websocket:
                self.assertRaises(KeyboardInterrupt, client.run)
            return websocket.call_args.args
        self.assertEqual(ca_file(), ('wss://ma:8095/ws', None))
        self.assertEqual(ca_file(ca_file='/ca.crt'),
                         ('wss://ma:8095/ws', '/ca.crt'))

    def test_config_error_does_not_leak_the_token(self):
        with tempfile.TemporaryDirectory() as directory:
            config = pathlib.Path(directory) / 'ma.conf'
            config.write_text('token = secret\n', encoding='utf-8')
            env = dict(os.environ, SNAPCAST_MUSIC_ASSISTANT_CONFIG=str(config))
            result = subprocess.run([sys.executable, str(SCRIPT), '--stream=x'], env=env,
                                    stdin=subprocess.DEVNULL, capture_output=True, text=True, timeout=30)
        self.assertEqual(result.returncode, 1)
        self.assertIn('Failed to read', result.stderr)
        self.assertNotIn('secret', result.stderr + result.stdout)


class WebSocketTest(unittest.TestCase):
    def setUp(self):
        self.script = load_script()

    def serve(self, handler, scheme='ws', context=None, ca_file=None, accept=None):
        """Connect to a server that calls handler(stream) after the handshake"""
        listener = socket.create_server(('127.0.0.1', 0))
        self.addCleanup(listener.close)

        def run():
            connection, _ = listener.accept()
            try:
                if context:
                    connection = context.wrap_socket(
                        connection, server_side=True)
                with connection, connection.makefile('rwb') as stream:
                    key = b''
                    while (line := stream.readline().strip()):
                        if line.startswith(b'Sec-WebSocket-Key: '):
                            key = line.split(b': ')[1]
                    digest = hashlib.sha1(
                        key + b'258EAFA5-E914-47DA-95CA-C5AB0DC85B11').digest()
                    # The first message arrives together with the handshake
                    stream.write(b'HTTP/1.1 101 Switching Protocols\r\nsec-websocket-accept: ' +
                                 (accept or base64.b64encode(digest)) + b'\r\n\r\n')
                    handler(stream)
                    stream.flush()
            except OSError:
                pass
        thread = threading.Thread(target=run, daemon=True)
        thread.start()
        self.addCleanup(thread.join, 5)
        client = self.script.WebSocket(
            f'{scheme}://127.0.0.1:{listener.getsockname()[1]}/ws', ca_file)
        self.addCleanup(client.close)
        return client

    @staticmethod
    def read_frame(stream):
        first, second = stream.read(2)
        size = second & 0x7f
        assert second & 0x80, 'Frames of the client must be masked'
        if size >= 126:
            size = int.from_bytes(stream.read(2 if size == 126 else 8), 'big')
        mask = stream.read(4)
        return first, bytes(byte ^ mask[i % 4] for i, byte in enumerate(stream.read(size)))

    def exchange(self, **kwargs):
        received = []

        def handler(stream):
            stream.write(b'\x81\x05hello')
            # fragmented message, interrupted by a ping
            stream.write(b'\x01\x02ab\x89\x01p\x80\x02cd')
            stream.write(b'\x81\x7e' + (300).to_bytes(2, 'big') + b'x' * 300)
            stream.write(
                b'\x81\x7f' + (200000).to_bytes(8, 'big') + b'y' * 200000)
            stream.flush()
            received.extend(self.read_frame(stream) for _ in range(3))
            stream.write(b'\x88\x02\x03\xe8')
            stream.flush()
            received.append(self.read_frame(stream))
        client = self.serve(handler, **kwargs)
        self.assertEqual(client.receive(), 'hello')
        self.assertEqual(client.receive(), 'abcd')
        self.assertEqual(client.receive(), 'x' * 300)
        self.assertEqual(client.receive(), 'y' * 200000)
        client.send('\u00e4')
        client.send('z' * 70000)
        self.assertIsNone(client.receive())
        self.doCleanups()
        self.assertEqual(received, [(0x8a, b'p'), (0x81, '\u00e4'.encode()),
                                    (0x81, b'z' * 70000), (0x88, b'\x03\xe8')])

    def test_messages(self):
        self.exchange()

    @unittest.skipUnless(shutil.which('openssl'), 'requires openssl')
    def test_tls(self):
        with tempfile.TemporaryDirectory() as directory:
            cert, key = (str(pathlib.Path(directory) / name)
                         for name in ('server.crt', 'server.key'))
            subprocess.run(['openssl', 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '2', '-subj', '/CN=test',
                            '-addext', 'subjectAltName=IP:127.0.0.1', '-keyout', key, '-out', cert],
                           check=True, capture_output=True, timeout=60)
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(cert, key)
            self.exchange(scheme='wss', context=context, ca_file=cert)
            # An unknown certificate must be rejected
            with self.assertRaises(ssl.SSLCertVerificationError):
                self.serve(lambda _: None, scheme='wss', context=context)

    def test_wrong_server(self):
        with self.assertRaises(ConnectionError):
            self.serve(lambda _: None, accept=b'wrong')

    def test_connection_lost(self):
        client = self.serve(lambda stream: stream.write(b'\x81\x05he'))
        self.assertRaises(ConnectionError, client.receive)

    def test_dead_connection(self):
        frames = []
        done = threading.Event()

        def handler(stream):
            stream.flush()
            frames.append(self.read_frame(stream))
            done.wait(5)
        with mock.patch.multiple(self.script.WebSocket, PING_INTERVAL=0.2, PING_TIMEOUT=0.5):
            client = self.serve(handler)
            self.assertRaises(TimeoutError, client.receive)
        done.set()
        self.assertEqual(frames, [(0x89, b'')])


if __name__ == '__main__':
    unittest.main()
