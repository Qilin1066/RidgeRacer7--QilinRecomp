#!/usr/bin/env python3
"""The pinned files' downloads (fetch_file.cmake, tools/player-kit/fetch-pinned.sh): a refused one is
tried again, from the third try on at the second address, and the file's SHA-256 still decides."""
import argparse
import hashlib
import http.server
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import threading
import unittest

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--cmake', default='cmake')
# (Windows' own bash.exe is a door to another system, which may not be there.)
parser.add_argument('--bash', default=None if os.name == 'nt' else shutil.which('bash'))
args = parser.parse_args()
root = Path(__file__).resolve().parents[2]
module = next(path for path in (root / 'cmake/fetch_file.cmake', root / 'host/fetch_file.cmake') if path.is_file())
CONTENTS = b'the pinned file\n'
RIGHT = hashlib.sha256(CONTENTS).hexdigest()


class Server(http.server.BaseHTTPRequestHandler):
    refuse = 0  # how many of the next requests of the first address are answered 503
    copies = True  # whether the second address has the file
    asked = []

    def do_GET(self):
        Server.asked.append(self.path)
        first = self.path.startswith('/raw/')
        if first and Server.refuse > 0:
            Server.refuse -= 1
            self.send_error(503)
        elif not first and not (Server.copies and self.path == '/copies/owner/name@v1/a/file'):
            self.send_error(404)
        else:
            self.send_response(200)
            self.send_header('Content-Length', str(len(CONTENTS)))
            self.end_headers()
            self.wfile.write(CONTENTS)

    def log_message(self, *_):
        pass


class Fetch:
    FIRST = '/raw/owner/name/v1/a/file'
    SECOND = '/copies/owner/name@v1/a/file'

    def setUp(self):
        self.server = http.server.ThreadingHTTPServer(('127.0.0.1', 0), Server)
        threading.Thread(target=self.server.serve_forever, daemon=True).start()
        self.address = f'http://127.0.0.1:{self.server.server_port}'
        self.folder = tempfile.TemporaryDirectory()
        self.to = Path(self.folder.name, 'file.txt')
        Server.refuse, Server.copies, Server.asked = 0, True, []

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.folder.cleanup()

    def test_refused_twice(self):
        Server.refuse, Server.copies = 2, False
        done = self.fetch(RIGHT)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.to.read_bytes(), CONTENTS)
        self.assertEqual(Server.asked, [self.FIRST, self.FIRST, self.SECOND, self.FIRST])

    def test_second_address(self):
        Server.refuse = 100
        done = self.fetch(RIGHT)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual(self.to.read_bytes(), CONTENTS)
        self.assertEqual(Server.asked, [self.FIRST, self.FIRST, self.SECOND])

    def test_own_repository(self):
        Server.refuse = 100
        self.assertNotEqual(self.fetch(RIGHT, '/raw/Qilin1066/name/v1/a/file').returncode, 0)
        self.assertEqual(Server.asked, ['/raw/Qilin1066/name/v1/a/file'] * 4)

    def test_wrong_file(self):
        done = self.fetch('0' * 64)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("isn't the pinned file", ' '.join((done.stdout + done.stderr).split()))
        self.assertEqual([path.name for path in Path(self.folder.name).iterdir() if path.suffix != '.cmake'], [])

    def test_gone(self):
        Server.refuse, Server.copies = 100, False
        done = self.fetch(RIGHT)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("can't download", ' '.join(done.stderr.split()))
        self.assertEqual(Server.asked.count(self.FIRST), 4)


class FetchFile(Fetch, unittest.TestCase):
    """fetch_file.cmake"""

    def fetch(self, sha256, path=Fetch.FIRST):
        script = Path(self.folder.name, 'fetch.cmake')
        script.write_text(f'set(QILIN_FETCH_PAUSES 0 0 0)\n'
                          f'set(QILIN_RAW_ADDRESS {self.address}/raw)\nset(QILIN_COPIES_ADDRESS {self.address}/copies)\n'
                          f'include("{module.as_posix()}")\n'
                          f'qilin_fetch_file({self.address}{path} "{self.to.as_posix()}" {sha256})\n', encoding='utf-8')
        return subprocess.run([args.cmake, '-P', str(script)], capture_output=True, text=True, timeout=60)

    def test_there_already(self):
        self.to.write_bytes(CONTENTS)
        self.assertEqual(self.fetch(RIGHT).returncode, 0)
        self.assertEqual(Server.asked, [], 'a right file was fetched again')
        self.to.write_bytes(b'cut short')
        self.assertEqual(self.fetch(RIGHT).returncode, 0)
        self.assertEqual(self.to.read_bytes(), CONTENTS)

    def test_real_addresses(self):
        script = Path(self.folder.name, 'addresses.cmake')
        script.write_text(f'include("{module.as_posix()}")\n'
                          'foreach(url https://raw.githubusercontent.com/a/b/c0/d/e.h https://raw.githubusercontent.com/Qilin1066/b/c0/e.h\n'
                          '        https://github.com/a/b/archive/refs/tags/v1.tar.gz https://github.com/a/b/releases/download/v1/b.tar.gz)\n'
                          '    qilin_second_address(second ${url})\n    message("${second};")\nendforeach()\n', encoding='utf-8')
        done = subprocess.run([args.cmake, '-P', str(script)], capture_output=True, text=True, timeout=60)
        self.assertEqual(done.stderr.split(), ['https://cdn.jsdelivr.net/gh/a/b@c0/d/e.h;', ';',
                                               'https://codeload.github.com/a/b/tar.gz/refs/tags/v1;', ';'])


@unittest.skipUnless(args.bash and shutil.which('curl'), 'no bash or no curl')
class FetchPinned(Fetch, unittest.TestCase):
    """tools/player-kit/fetch-pinned.sh"""

    def fetch(self, sha256, path=Fetch.FIRST):
        env = dict(os.environ, QILIN_FETCH_PAUSES='0 0 0', QILIN_RAW_ADDRESS=self.address + '/raw',
                   QILIN_COPIES_ADDRESS=self.address + '/copies')
        return subprocess.run([args.bash, (root / 'tools/player-kit/fetch-pinned.sh').as_posix(), self.address + path,
                               self.to.as_posix(), sha256], capture_output=True, text=True, timeout=60, env=env)


unittest.main(argv=[__file__])
