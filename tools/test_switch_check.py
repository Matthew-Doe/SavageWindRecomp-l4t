#!/usr/bin/env python3
"""tools/switch_check.py on a made-up dump: python3 tools/test_switch_check.py"""
import os, struct, tempfile, unittest, zlib

from switch_check import SECTIONS, Problem, check, path_hash, read_table

FILES = {'exefs/main': b'code', 'romfs/Pack/a.pack': b'pack', 'romfs/b': b'', 'aoc1/c': b'dlc',
         'aoc2/System/AocVersion.txt': b'3.0'}


class Check(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dump = os.path.join(tmp.name, 'dump')
        for rel, data in FILES.items():
            self.put(rel, data)
        rows = {s: sorted((path_hash(r.split('/', 1)[1]), len(d), zlib.crc32(d))
                          for r, d in FILES.items() if r.startswith(s + '/')) for s in SECTIONS}
        self.path = os.path.join(tmp.name, 'table')
        with open(self.path, 'wb') as f:
            f.write(b'SWGF' + struct.pack('<I16s3I', 1, b'1.9.0', *(len(rows[s]) for s in SECTIONS)))
            for s in SECTIONS:
                for row in rows[s]:
                    f.write(struct.pack('<QII', *row))
        self.table = read_table(self.path)

    def put(self, rel, data):
        path = os.path.join(self.dump, *rel.split('/'))
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, 'wb') as f:
            f.write(data)

    def problems(self, **kw):
        return check(self.dump, self.table, **kw)[0]

    def test_good(self):
        problems, good = check(self.dump, self.table)
        self.assertEqual(problems, [])
        self.assertEqual({(r, s, c) for r, s, c in good}, {(r, len(d), zlib.crc32(d)) for r, d in FILES.items()})

    def test_same_size_but_damaged(self):
        self.put('romfs/Pack/a.pack', b'pacK')
        self.assertEqual(self.problems(), [Problem('damaged', 'romfs/Pack/a.pack')])
        self.assertNotIn('romfs/Pack/a.pack', [g[0] for g in check(self.dump, self.table)[1]])
        self.assertEqual(self.problems(quick=True), [])  # what --quick cannot see

    def test_cut_short(self):
        self.put('exefs/main', b'cod')
        self.assertEqual(self.problems(quick=True), [Problem('damaged', 'exefs/main')])

    def test_missing(self):
        os.remove(os.path.join(self.dump, 'romfs', 'b'))
        self.assertEqual(self.problems(), [Problem('missing', 'romfs (1 of 2 files)')])

    def test_extra(self):
        for rel in ('romfs/mod', 'romfs/Thumbs.db', 'romfs/._b', 'exefs/other', 'aoc1/other'):
            self.put(rel, b'x')
        self.assertEqual(self.problems(), [Problem('extra', 'romfs/mod')])

    def test_dlc_is_optional(self):
        os.remove(os.path.join(self.dump, 'aoc1', 'c'))
        self.assertEqual(self.problems(dlc=False), [])
        self.assertEqual(self.problems(), [Problem('missing', 'aoc1 (1 of 1 files)')])

    def test_second_dlc_folder(self):
        os.remove(os.path.join(self.dump, 'aoc2', 'System', 'AocVersion.txt'))
        self.assertEqual(self.problems(), [Problem('missing', 'aoc2/System/AocVersion.txt')])
        self.assertEqual(self.problems(dlc=False), [])

    def test_wrong_folder(self):
        self.assertEqual(len([p for p in check('/nonexistent', self.table)[0] if p.kind == 'missing']), 4)

    def test_broken_table(self):
        with open(self.path, 'ab') as f:
            f.write(b'x')
        with self.assertRaises(ValueError):
            read_table(self.path)


if __name__ == '__main__':
    unittest.main()
