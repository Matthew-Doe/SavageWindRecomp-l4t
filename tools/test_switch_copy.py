#!/usr/bin/env python3
"""tools/switch_copy.py into a folder: python3 tools/test_switch_copy.py"""
import os, sys, tempfile, unittest, zlib

from switch_copy import RECEIVER, Failed, copy, receiver

DATA = {'romfs/Pack/a b.pack': b'pack' * 700000, 'romfs/empty': b'', 'exefs/main': b'code', 'swgame.so': b'lib'}


class Copy(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.here, self.there = os.path.join(tmp.name, 'here'), os.path.join(tmp.name, 'there')
        self.files = []
        for rel, data in DATA.items():
            full = os.path.join(self.here, *rel.split('/'))
            os.makedirs(os.path.dirname(full), exist_ok=True)
            with open(full, 'wb') as f:
                f.write(data)
            self.files.append((rel, full, len(data), zlib.crc32(data)))

    def copy(self, files=None, command=None):
        return copy(files or self.files, self.there, command or receiver(None))

    def path(self, rel):
        return os.path.join(self.there, *rel.split('/'))

    def same(self):
        for rel, data in DATA.items():
            with open(self.path(rel), 'rb') as f:
                self.assertEqual(f.read(), data, rel)
        self.assertFalse(os.path.exists(self.path('.switch-copy.part')))

    def test_copies_then_has_nothing_to_do(self):
        self.assertEqual(self.copy(), 4)
        self.same()
        self.assertEqual(self.copy(), 0)

    def test_replaces_only_a_damaged_file_and_leaves_others(self):
        self.copy()
        with open(self.path('exefs/main'), 'wb') as f:
            f.write(b'codE')
        with open(self.path('mine'), 'wb') as f:
            f.write(b'x')
        self.assertEqual(self.copy(), 1)
        self.same()
        self.assertTrue(os.path.exists(self.path('mine')))

    def test_file_changed_after_the_check(self):
        with open(os.path.join(self.here, 'exefs', 'main'), 'wb') as f:
            f.write(b'codE')
        with self.assertRaisesRegex(Failed, 'exefs/main arrived damaged'):
            self.copy()
        self.assertFalse(os.path.exists(self.path('exefs/main')))

    def test_file_cut_short_after_the_check(self):
        with open(os.path.join(self.here, 'exefs', 'main'), 'wb') as f:
            f.write(b'c')
        with self.assertRaisesRegex(Failed, 'became shorter'):
            self.copy()

    def test_stays_in_its_folder(self):
        for rel in ('../out', '/out', 'a//b', 'a/../../out', 'c:/out', '..\\out'):
            with self.assertRaisesRegex(Failed, 'unsafe'):
                self.copy([(rel, self.files[2][1], 4, 0)])

    def test_no_room(self):
        with self.assertRaisesRegex(Failed, 'not enough free space'):
            self.copy([('big', self.files[2][1], 1 << 60, 0)])

    def test_other_side_missing_or_broken(self):
        for code in ('', 'import sys; sys.stdin.readline(); print(\'{"need": [0]}\', flush=True)'):
            with self.assertRaises(Failed):
                self.copy(command=[sys.executable, '-c', code])

    def test_ssh_command_carries_the_same_program(self):
        import base64, re
        command = receiver('user@host')
        self.assertEqual(command[-2], 'user@host')
        self.assertEqual(base64.b64decode(re.search(r"'([A-Za-z0-9+/=]+)'", command[-1])[1]).decode(), RECEIVER)

    def test_no_connection_says_what_to_check(self):
        with self.assertRaisesRegex(Failed, 'SSH turned on'):  # (port 1: nobody listens there)
            self.copy(command=['ssh', '-p', '1', 'nobody@127.0.0.1', 'true'])
        with self.assertRaisesRegex(Failed, 'missing on this PC'):
            self.copy(command=['ssh-is-not-installed'])


if __name__ == '__main__':
    unittest.main()
