#!/usr/bin/env python3
"""Tests for the album art support of meta_mpd.py, using a fake MPD client."""

import base64
import importlib.util
import io
import json
import pathlib
import sys
import types
import unittest
from unittest import mock

SCRIPT = pathlib.Path(__file__).parent.parent / 'server/etc/plug-ins/meta_mpd.py'
JPG = b'\xff\xd8\xff\xe0 embedded'
PNG = b'\x89PNG\r\n\x1a\n folder'


class MPDError(Exception):
    pass


class CommandError(MPDError):
    pass


class FakeMPDClient:
    """Implements just what is needed by the script"""
    embedded = {}
    folder = {}

    def __init__(self):
        self.calls = []
        self.written = []
        self.song = {'file': 'a.flac', 'artist': 'Artist',
                     'album': 'Album', 'title': 'Title', 'id': '1'}
        self._sock = mock.Mock()

    def fileno(self):
        return 0

    def connect(self, host, port):
        pass

    def commands(self):
        return ['readpicture', 'albumart']

    def currentsong(self):
        return dict(self.song)

    def status(self):
        return {'state': 'play', 'songid': '1', 'elapsed': '1.0'}

    def readpicture(self, uri):
        self.calls.append(('readpicture', uri))
        return {'binary': self.embedded[uri]} if uri in self.embedded else {}

    def albumart(self, uri):
        self.calls.append(('albumart', uri))
        if uri not in self.folder:
            raise CommandError('No file exists')
        return {'binary': self.folder[uri]}

    def _write_command(self, *args):
        self.written.append(args)

    def _fetch_object(self):
        return {}

    def _fetch_objects(self, *args):
        return []


def load_script():
    glib = types.SimpleNamespace(IO_IN=1, IO_HUP=16, PRIORITY_DEFAULT=0,
                                 timeout_add_seconds=mock.Mock(return_value=1),
                                 io_add_watch=mock.Mock(return_value=1))
    musicbrainz = mock.MagicMock()
    musicbrainz.musicbrainz.ResponseError = type(
        'ResponseError', (Exception,), {})
    modules = {
        'mpd': types.SimpleNamespace(MPDClient=FakeMPDClient, MPDError=MPDError, CommandError=CommandError),
        'dbus': mock.MagicMock(), 'dbus.mainloop': mock.MagicMock(), 'dbus.mainloop.glib': mock.MagicMock(),
        'musicbrainzngs': musicbrainz,
        'fcntl': mock.MagicMock(),
        'gi': mock.MagicMock(), 'gi.repository': types.SimpleNamespace(GLib=glib),
    }
    spec = importlib.util.spec_from_file_location('meta_mpd', SCRIPT)
    module = importlib.util.module_from_spec(spec)
    with mock.patch.dict(sys.modules, modules):
        spec.loader.exec_module(module)
    module.logger = mock.Mock()
    return module


class MetaMpdTest(unittest.TestCase):
    def setUp(self):
        self.script = load_script()
        FakeMPDClient.embedded = {}
        FakeMPDClient.folder = {}
        self.wrapper = self.script.MPDWrapper(
            {'mpd-host': 'localhost', 'mpd-port': 6600, 'mpd-password': None})
        self.wrapper._art_commands = ['readpicture', 'albumart']

    def update(self):
        with mock.patch('sys.stdout', new_callable=io.StringIO) as stdout:
            self.wrapper._update_properties()
        return [json.loads(line)['params'].get('metadata', {}) for line in stdout.getvalue().splitlines()]

    def test_embedded_picture_is_preferred(self):
        FakeMPDClient.embedded = {'a.flac': JPG}
        FakeMPDClient.folder = {'a.flac': PNG}
        metadata = self.update()[-1]
        self.assertEqual(metadata['artData'], {
                         'data': base64.b64encode(JPG).decode(), 'extension': 'jpg'})
        self.assertNotIn('artUrl', metadata)
        self.script.musicbrainzngs.search_releases.assert_not_called()

    def test_folder_picture(self):
        FakeMPDClient.folder = {'a.flac': PNG}
        self.assertEqual(self.update()[-1]['artData']['extension'], 'png')

    def test_musicbrainz_fallback(self):
        self.script.musicbrainzngs.search_releases.return_value = {
            'release-list': [{'id': 'release'}]}
        self.script.musicbrainzngs.get_image_list.return_value = {'images': [
            {'types': ['Front'], 'approved': True, 'thumbnails': {'small': 'http://cover'}}]}
        metadata = self.update()[-1]
        self.assertEqual(metadata['artUrl'], 'http://cover')
        self.assertNotIn('artData', metadata)

    def test_picture_is_fetched_once_per_song(self):
        FakeMPDClient.embedded = {'a.flac': JPG}
        self.update()
        self.wrapper.client.song['title'] = 'Other title'
        self.assertIn('artData', self.update()[-1])
        self.assertEqual(self.wrapper.client.calls,
                         [('readpicture', 'a.flac')])

    def test_unusable_pictures_are_ignored(self):
        FakeMPDClient.embedded = {
            'a.flac': JPG + bytes(self.script.MAX_ART_SIZE)}
        FakeMPDClient.folder = {'a.flac': b'not an image'}
        self.wrapper._currentsong = {'file': 'a.flac'}
        self.assertIsNone(self.wrapper.get_mpd_albumart())

    def test_connection_error_is_not_retried_for_the_same_song(self):
        self.wrapper.reconnect = mock.Mock()
        self.wrapper.client.readpicture = mock.Mock(side_effect=OSError)
        self.update()
        self.wrapper.reconnect.assert_called_once()
        self.assertIsNone(self.wrapper.get_mpd_albumart())
        self.wrapper.client.readpicture.assert_called_once()


if __name__ == '__main__':
    unittest.main()
