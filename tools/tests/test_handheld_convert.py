#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Tests tools/handheld/convert.py on a made-up disc (no game data).

  GALAXY_CONVERT_LIB=<galaxy-convert.so for this computer> python3 tools/tests/test_handheld_convert.py
"""
import math
import os
import shutil
import signal
import struct
import subprocess
import sys
import tempfile
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
TOOLS = os.path.dirname(HERE)
sys.path[:0] = [HERE, os.path.join(TOOLS, 'cook'), TOOLS, os.path.join(TOOLS, 'handheld')]
import cook  # noqa: E402
import convert as handheld  # noqa: E402
import dol_data  # noqa: E402
import make_test_disc  # noqa: E402

CONVERT = os.path.join(TOOLS, 'handheld', 'convert.py')


def yaz0(data):
    """Stores data as Yaz0, repeats of the byte before as runs."""
    out, at = bytearray(b'Yaz0' + struct.pack('>I', len(data)) + bytes(8)), 0
    while at < len(data):
        code, body = 0, b''
        for bit in range(8):
            run = 0
            while at and run < 17 and at + run < len(data) and data[at + run] == data[at - 1]:
                run += 1
            if run > 2:
                body += bytes(((run - 2) << 4, 0))
                at += run
            elif at < len(data):
                code |= 0x80 >> bit
                body += data[at:at + 1]
                at += 1
        out += bytes((code,)) + body
    return bytes(out)


def bcsv(columns, rows, strings=b'a\0'):
    """columns: names (all strings)."""
    size = 4 * len(columns)
    head = struct.pack('>iiii', rows, len(columns), 16 + 12 * len(columns), size)
    for i, name in enumerate(columns):
        head += struct.pack('>IIHBB', dol_data.jmap_hash(name), 0xFFFFFFFF, 4 * i, 0, 6)
    data = head + bytes(size * rows) + strings
    return data + b'@' * (-len(data) % 32)


def rarc(folder, files):
    """files: (name, data, flags) in one folder below the root."""
    names = b'.\0..\0'
    def name(text):
        nonlocal names
        at = len(names)
        names += text.encode() + b'\0'
        return at
    root, sub = name('root'), name(folder)
    entries, data = [(0xFFFF, 0, 0x02000000 | sub, 1, 0x10)], b''
    for i, (file_name, blob, flags) in enumerate(files):
        entries.append((i, 0, flags << 24 | name(file_name), len(data), len(blob)))
        data += blob + bytes(-len(blob) % 32)
    names += bytes(-len(names) % 32)
    nodes = struct.pack('>IIHHI', 0x524F4F54, root, 0, 1, 0) + struct.pack('>IIHHI', 0x53554220, sub, 0, len(files), 1)
    table = b''.join(struct.pack('>HHIIII', *e, 0) for e in entries)
    table += bytes(-len(table) % 32)
    info = struct.pack('>IIIIIIHHI', 2, 0x20, len(entries), 0x20 + len(nodes), len(names),
                       0x20 + len(nodes) + len(table), len(files), 0x100, 0)
    body = info + nodes + table + names
    return struct.pack('>4sIIIIIII', b'RARC', 0x20 + len(body) + len(data), 0x20, len(body), len(data), len(data), 0, 0) + body + data


def make_game(folder, count=60):
    """An extracted disc with a bit of everything the converter treats differently."""
    table = bcsv(['name', 'x'], 40)
    nested = rarc('inner', [('T.bcsv', table, 0x11)])
    archive = rarc('stuff', [('Table.bcsv', table, 0x11), ('packed.bcsv', yaz0(table), 0x95), ('nested.arc', yaz0(nested), 0x95),
                             ('note.txt', b'text' * 9, 0x11), ('raw.txt', yaz0(b'z' * 500), 0x95)])
    ast = bytearray(b'STRM' + bytes(0x3C))
    struct.pack_into('>H', ast, 0x0C, 2)
    ast += b'BLCK' + struct.pack('>I', 0x40) + bytes(range(24)) + bytes(0x80)
    files = {'UsEnglish/MessageData/Message.arc': yaz0(archive), 'AudioRes/Stream/a.ast': bytes(ast),
             'AudioRes/waves.aw': os.urandom(3 * 1024 * 1024 + 5), 'MovieData/Prologue.thp': os.urandom(70000),
             'StageData/list.bcsv': table, 'empty.txt': b''}
    for i in range(count):
        files['ObjectData/%s.arc' % ('Coin' if not i else 'Obj%03d' % i)] = yaz0(
            rarc('obj', [('t.bcsv', bcsv(['name', 'n%d' % i], 200 + i), 0x11), ('noise.dat', os.urandom(3000 * (i % 7)), 0x11)]))
    tree = {}
    for path, data in files.items():
        node = tree
        *folders, last = path.split('/')
        for part in folders:
            node = node.setdefault(part, {})
        node[last] = path
        target = os.path.join(folder, 'files', path)
        os.makedirs(os.path.dirname(target), exist_ok=True)
        with open(target, 'wb') as fh:
            fh.write(data)
    entries, names, offset = [None], b'', [0x40000]

    def walk(node, index):
        nonlocal names
        for name, value in sorted(node.items()):
            at, here = len(names), len(entries)
            names += name.encode() + b'\0'
            if isinstance(value, dict):
                entries.append(None)
                walk(value, here)
                entries[here] = (1 << 24 | at, index, len(entries))
            else:
                entries.append((at, offset[0] >> 2, len(files[value])))
                offset[0] += (len(files[value]) + 0x3F) & ~0x1F
    walk(tree, 0)
    entries[0] = (1 << 24, 0, len(entries))
    os.makedirs(os.path.join(folder, 'sys'))
    with open(os.path.join(folder, 'sys', 'fst.bin'), 'wb') as fh:
        fst = b''.join(struct.pack('>III', *e) for e in entries) + names
        fh.write(fst + bytes(-len(fst) % 4))
    embedded = os.path.join(folder, 'embedded')
    os.makedirs(embedded)
    for name, data in {
            'a.arc': rarc('layoutdata', [('ErrorMessageWindow.arc', yaz0(nested), 0x95)]),
            'b.bcsv': bcsv(['name', 'progress'], 5),
            'c.bcsv': bcsv(['name', 'MapPaneName', 'PowerStarNum', 'd', 'e', 'f', 'g'], 5)}.items():
        with open(os.path.join(embedded, name), 'wb') as fh:
            fh.write(data)
    dol = make_test_disc.stand_in_dol(embedded)
    with open(os.path.join(folder, 'sys', 'main.dol'), 'wb') as fh:
        fh.write(dol)
    return dol


def tree(folder):
    out = {}
    for path, _, names in os.walk(folder):
        for name in names:
            with open(os.path.join(path, name), 'rb') as fh:
                out[os.path.relpath(os.path.join(path, name), folder)] = fh.read()
    return out


class HandheldConvert(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.base = tempfile.mkdtemp()
        cls.game = os.path.join(cls.base, 'game')
        dol = make_game(cls.game)
        cls.rvz = os.path.join(cls.base, 'game.rvz')
        make_test_disc.make(cls.game, cls.rvz, dol)
        cls.other = os.path.join(cls.base, 'other.rvz')
        make_test_disc.make(cls.game, cls.other, dol, 'RSBE01')
        cooked = os.path.join(cls.base, 'cooked')
        assert cook.convert(cls.game, cooked, jobs=2) == 0
        cls.expected = tree(cooked)

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.base, ignore_errors=True)  # on FUSE a file closed a moment ago can be in the way

    def setUp(self):
        self.port = tempfile.mkdtemp(dir=self.base)
        os.makedirs(os.path.join(self.port, 'disc'))
        os.makedirs(os.path.join(self.port, 'data'))
        with open(os.path.join(self.port, 'data', 'put_game_files_here.txt'), 'w'):
            pass

    def path(self, *names):
        return os.path.join(self.port, *names)

    def put(self, image, name='My Galaxy (USA).rvz'):
        os.link(image, self.path('disc', name))

    def convert(self, *folders, **kwargs):
        return subprocess.run([sys.executable, CONVERT, self.port, *folders], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=120, **kwargs)

    def check_done(self, cleaned=True):
        result = tree(self.path('data'))
        result.pop('put_game_files_here.txt', None)
        self.assertEqual(sorted(result), sorted(self.expected))
        self.assertEqual([n for n in result if result[n] != self.expected[n]], [])
        self.assertEqual(os.path.exists(self.path('.converting')), not cleaned)

    def failed(self, run, text):
        self.assertEqual(run.returncode, 1, run.stdout)
        errors = [line for line in run.stdout.splitlines() if line.startswith('ERROR: ')]
        self.assertEqual(len(errors), 1, run.stdout)
        self.assertIn(text, errors[0])
        self.assertNotIn('Traceback', run.stdout)
        self.assertFalse(os.path.exists(self.path('data', 'sys')))

    def test_same_as_the_pc_converter(self):
        self.put(self.rvz)
        run = self.convert()
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertIn('100%', run.stdout)
        self.check_done()
        self.assertTrue(os.path.exists(self.path('disc', 'My Galaxy (USA).rvz')))

    def test_finds_the_disc_among_other_games(self):
        roms = self.path('wii')
        os.makedirs(roms)
        os.link(self.other, os.path.join(roms, 'A game.rvz'))
        os.link(self.rvz, os.path.join(roms, 'Galaxy.rvz'))
        run = self.convert('/nowhere', roms)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.check_done()

    def test_killed_again_and_again(self):
        self.put(self.rvz)
        code = ('import convert, sys, time\n'
                'convert.SAVE_SECONDS = 0\n'
                'real = convert.convert_file\n'
                'def slow(*args):\n'
                '    time.sleep(0.05)\n'
                '    return real(*args)\n'
                'convert.convert_file = slow\n'
                'sys.argv = ["convert.py", sys.argv[1]]\n'
                'sys.exit(convert.main())\n')
        command = [sys.executable, '-c', code, self.port]
        env = dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT))
        kills = 0
        for attempt in range(40):
            process = subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, start_new_session=True)
            time.sleep(0.3 + 0.02 * attempt)
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
                kills += 1
                self.assertFalse(os.path.exists(self.path('data', 'sys', 'fst.bin')) and not os.path.isdir(self.path('data', 'files')))
            output = process.communicate()[0].decode()
            ready = os.path.exists(self.path('data', 'sys', 'fst.bin'))
            if process.returncode == 0 or ready:  # ready: the launcher starts the game from now on
                break
        self.assertGreater(kills, 2)
        self.assertTrue(ready, output)
        self.check_done(cleaned=not os.path.exists(self.path('.converting')))

    def test_goes_on_and_mistrusts_damaged_files(self):
        self.put(self.rvz)
        lib = handheld.load_native()
        disc = handheld.Disc(lib, self.rvz)
        header = disc.header()
        work = self.path('.converting')
        os.makedirs(work)
        key = 'converter %d, disc RMGE01-%d-%d, %s' % (handheld.VERSION, header[6], header[7],
                                                       handheld.hashlib.sha1(disc.fst()).hexdigest())
        progress = handheld.Progress(work, key)
        jobs = [(p, o, s, cook.job_mode(p)) for p, o, s in disc.files() if p.startswith('ObjectData')][:10]
        for job in jobs:
            progress.add(job[0], handheld.convert_file(disc, job, work)[0])
        progress.save()
        with open(os.path.join(work, 'files', jobs[3][0]), 'wb'):
            pass  # as a power cut can leave it
        with open(os.path.join(work, 'progress.txt'), 'a') as fh:
            fh.write('12 ObjectData/cut o')
        run = self.convert()
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertIn('9 files are done', run.stdout)
        self.check_done()

    def test_starts_over_with_another_disc(self):
        self.put(self.rvz)
        os.makedirs(self.path('.converting', 'files'))
        for name, text in (('progress.txt', 'converter 1, disc RMGP01-0-0, x\n3 old.txt\n'), ('files/old.txt', 'old')):
            with open(self.path('.converting', name), 'w') as fh:
                fh.write(text)
        self.assertEqual(self.convert().returncode, 0)
        self.check_done()

    def test_finishes_an_interrupted_move(self):
        shutil.copytree(os.path.join(self.base, 'cooked', 'files'), self.path('data', 'files'))
        shutil.copytree(os.path.join(self.base, 'cooked', 'sys'), self.path('.converting', 'sys'))
        with open(self.path('.converting', 'complete'), 'w'):
            pass
        run = self.convert()  # needs no disc image any more
        self.assertEqual(run.returncode, 0, run.stdout)
        self.check_done()

    def test_messages(self):
        self.failed(self.convert(), 'No disc image found')
        self.put(self.other)
        self.failed(self.convert(), 'is not Super Mario Galaxy')
        os.remove(self.path('disc', 'My Galaxy (USA).rvz'))
        with open(self.path('disc', 'Galaxy.wbfs'), 'wb') as fh:
            fh.write(b'WBFS')
        self.failed(self.convert(), 'Convert File')

    def test_check(self):
        self.failed(self.convert_check(), 'No disc image found')
        self.put(self.rvz)
        run = self.convert_check()
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertFalse(os.path.exists(self.path('data', 'files')))

    def convert_check(self):
        return subprocess.run([sys.executable, CONVERT, '--check', self.port], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, timeout=60)

    def test_incomplete_image(self):
        with open(self.rvz, 'rb') as src, open(self.path('disc', 'cut.rvz'), 'wb') as dst:
            dst.write(src.read()[:-1000])
        self.failed(self.convert(), 'incomplete')

    def test_damaged_image(self):
        with open(self.rvz, 'rb') as src:
            data = bytearray(src.read())
        # (Damage inside a block that zstd stored as it was goes unseen: RVZ has no checksum for it.)
        data[len(data) // 4:len(data) * 3 // 4] = bytes(len(data) * 3 // 4 - len(data) // 4)
        with open(self.path('disc', 'damaged.rvz'), 'wb') as dst:
            dst.write(data)
        self.failed(self.convert(), 'damaged')

    def test_leaves_existing_files_alone(self):
        self.put(self.rvz)
        os.makedirs(self.path('data', 'files'))
        with open(self.path('data', 'files', 'mine'), 'w') as fh:
            fh.write('x')
        self.failed(self.convert(), 'already has a files folder')
        self.assertTrue(os.path.exists(self.path('data', 'files', 'mine')))

    def test_not_twice_at_once(self):
        self.put(self.rvz)
        os.makedirs(self.path('.converting'))
        with open(self.path('.converting', 'lock'), 'w') as fh:
            handheld.fcntl.flock(fh, handheld.fcntl.LOCK_EX)
            self.failed(self.convert(), 'still being converted')

    def test_a_worker_the_system_stops(self):
        """The first worker process dies on its first file, as when memory runs out."""
        self.put(self.rvz)
        flag = self.path('flag')
        code = ('import convert, os, sys\n'
                'real = convert.convert_file\n'
                'def once(*args):\n'
                '    try: os.close(os.open(%r, os.O_CREAT | os.O_EXCL))\n'
                '    except FileExistsError: return real(*args)\n'
                '    os.kill(os.getpid(), 9)\n'
                'convert.convert_file = once\n'
                'sys.argv = ["convert.py", %r]\n'
                'sys.exit(convert.main())\n') % (flag, self.port)
        run = subprocess.run([sys.executable, '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             env=dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT)), timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertIn('one at a time', run.stdout)
        self.check_done()

    def test_says_that_it_cools_down(self):
        self.put(self.rvz)
        code = ('import convert, sys\n'
                'convert.STEP = 0.01\n'
                'temperatures = iter([70, 59])\n'
                'convert.temperature = lambda: next(temperatures, 40)\n'
                'sys.argv = ["convert.py", %r]\n'
                'sys.exit(convert.main())\n') % self.port
        run = subprocess.run([sys.executable, '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             env=dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT)), timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertEqual(run.stdout.count('Letting the device cool down'), 1)
        self.check_done()

    def test_rests_in_the_middle_of_files(self):
        """The timer that looks at the temperature goes off all the time, wherever the work is."""
        self.put(self.rvz)
        code = ('import convert, sys\n'
                'convert.STEP = 0.0005\n'
                'convert.temperature = lambda: 56\n'
                'sys.argv = ["convert.py", %r]\n'
                'sys.exit(convert.main())\n') % self.port
        run = subprocess.run([sys.executable, '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             env=dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT)), timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.check_done()

    def slow_and_warm(self, more=''):
        """Seconds of rest of a run in which a file is 0.05 s of work and the device has 58 C."""
        self.put(self.rvz)
        code = ('import convert, sys, time\n'
                'convert.STEP = 0.02\n'
                'convert.temperature = lambda: 58\n'
                'real = convert.convert_file\n'
                'def slow(*args):\n'
                '    end = time.process_time() + 0.05\n'
                '    while time.process_time() < end: pass\n'
                '    return real(*args)\n'
                'convert.convert_file = slow\n'
                '%s\n'
                'sys.argv = ["convert.py", %r]\n'
                'sys.exit(convert.main())\n') % (more, self.port)
        blocked = {signal.SIGALRM, signal.SIGTERM, signal.SIGINT, signal.SIGCHLD}
        before = signal.pthread_sigmask(signal.SIG_BLOCK, blocked)  # as SDL does; the child inherits it
        try:
            run = subprocess.run([sys.executable, '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                 env=dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT)), timeout=120)
        finally:
            signal.pthread_sigmask(signal.SIG_SETMASK, before)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.check_done()
        return int([line for line in run.stdout.splitlines() if line.startswith('  rests ')][0].split()[1])

    def test_rests_when_started_with_signals_blocked(self):
        """65 files of 0.05 s and as much rest as work: about 3 seconds."""
        self.assertGreaterEqual(self.slow_and_warm(), 2)

    def test_rests_without_the_timer(self):
        self.assertGreaterEqual(self.slow_and_warm('convert.signal.setitimer = lambda *_: None'), 2)

    def test_clean_up_cannot_fail_a_finished_game(self):
        """As on a FUSE card, where the folder of a file that is still open does not go away."""
        self.put(self.rvz)
        code = ('import convert, os, sys\n'
                'real = os.rmdir\n'
                'def rmdir(path, **more):\n'
                '    if str(path).endswith(".converting"): raise OSError(39, "Directory not empty")\n'
                '    return real(path, **more)\n'
                'os.rmdir = rmdir\n'
                'sys.argv = ["convert.py", %r]\n'
                'sys.exit(convert.main())\n') % self.port
        run = subprocess.run([sys.executable, '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             env=dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT)), timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.assertIn('Done.', run.stdout)
        self.assertNotIn('ERROR', run.stdout)
        self.check_done(cleaned=False)

    def test_percent_goes_up_evenly(self):
        """With the seconds of work a handheld needed for the real game."""
        jobs = [('f%d' % n, n, 10120000, 'file') for n in range(74)] + [('a%d' % n, n, 96000, 'archive') for n in range(2233)]
        took = {'file': 130 / 74, 'archive': 337 / 2233}
        clock, spent, total = handheld.Clock(jobs, {}), 0.0, 130 + 337
        self.assertEqual(clock.percent(), 0)
        for job in jobs:
            clock.add(job, {'worked': took[job[3]], 'rested': 0.0})
            spent += took[job[3]]
            self.assertLess(abs(clock.percent() - 100 * spent / total), 4)
        self.assertEqual(clock.percent(), 100)

    def test_a_python_with_little_in_it(self):
        """As on Knulli, and stricter: no optional module the converter could do without, and no codec but the built-in ones."""
        self.put(self.rvz)
        code = ('import sys\n'
                'out = set("""asyncio bz2 _bz2 concurrent curses _curses dbm decimal _decimal email http logging lzma _lzma multiprocessing\n'
                '    _multiprocessing pickle _pickle queue readline select selectors socket _socket sqlite3 _sqlite3 ssl _ssl subprocess\n'
                '    tempfile tkinter _tkinter unicodedata unittest urllib uuid xml zipfile _codecs_jp _multibytecodec""".split())\n'
                'class Little:\n'
                '    def find_spec(self, name, path=None, target=None):\n'
                '        parts = name.split(".")\n'
                '        if parts[0] == "encodings" and parts[-1] not in ("encodings", "aliases", "ascii", "latin_1", "utf_8"):\n'
                '            raise ModuleNotFoundError("left out: " + name, name=name)\n'
                '        if parts[0] in out:\n'
                '            raise ModuleNotFoundError("left out: " + name, name=name)\n'
                'sys.meta_path.insert(0, Little())\n'
                'for name in [n for n in sys.modules if n.startswith("encodings.")]:\n'
                '    if name.split(".")[1] not in ("aliases", "ascii", "latin_1", "utf_8"): del sys.modules[name]\n'
                'try: b"x".decode("shift_jis")\n'
                'except LookupError: pass\n'
                'else: sys.exit("shift_jis is still there")\n'
                'import convert\n'
                'sys.argv = ["convert.py", %r]\n'
                'sys.exit(convert.main())\n') % self.port
        run = subprocess.run([sys.executable, '-S', '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                             env=dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT)), timeout=120)
        self.assertEqual(run.returncode, 0, run.stdout)
        self.check_done()

    def test_does_not_blame_the_disc_for_a_fault(self):
        self.put(self.rvz)
        for broken in ('convert.cook.dol_data.rarc_list', 'convert.cook.cook_archive'):
            code = ('import convert, sys\n'
                    'def fail(*args): raise LookupError("unknown encoding: x")\n'
                    '%s = fail\n'
                    'sys.argv = ["convert.py", %r]\n'
                    'sys.exit(convert.main())\n') % (broken, self.port)
            run = subprocess.run([sys.executable, '-c', code], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                                 env=dict(os.environ, PYTHONPATH=os.path.dirname(CONVERT)), timeout=120)
            self.assertEqual(run.returncode, 1, run.stdout)
            error = [line for line in run.stdout.splitlines() if line.startswith('ERROR: ')][-1]
            self.assertIn('unknown encoding', error)
            self.assertIn('a fault in the converter', error)

    def test_screen_closed(self):
        """The reader of the output goes away: it stops, and goes on next time."""
        self.put(self.rvz)
        process = subprocess.Popen([sys.executable, CONVERT, self.port], stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        process.stdout.readline()
        process.stdout.close()
        self.assertEqual(process.wait(60), 1)
        self.assertEqual(self.convert().returncode, 0)
        self.check_done()


class Collision(unittest.TestCase):
    def test_native_octree_is_the_same(self):
        """Bumpy planets of all sizes, built with and without the native library."""
        def planet(rings, radius, bump, about):
            def at(i, j):
                a, b = math.pi * i / rings, math.pi * (j % (2 * rings)) / rings
                r = radius * (1 + bump * math.sin(7 * a) * math.cos(5 * b))
                return (about + r * math.sin(a) * math.cos(b), r * math.cos(a) - about, r * math.sin(a) * math.sin(b))
            corners = [(at(i, j), at(i + 1, j), at(i + 1, j + 1), at(i, j + 1)) for i in range(rings) for j in range(2 * rings)]
            return [t for a, b, c, d in corners for t in ((a, c, b), (a, d, c))]

        collision = cook.collision
        self.addCleanup(setattr, collision, '_native', collision._native)
        for rings, radius, bump, about, thickness in ((3, 40, 0, 0, 5), (12, 900, 0.3, 77.7, 40), (20, 3000, 0.04, -512, 80),
                                                      (16, 2048, 0.0, 0, 300)):
            triangles = planet(rings, radius, bump, about)
            collision._native = None
            slow = collision.build_kcl(triangles, thickness)
            handheld.load_native()
            self.assertIsNotNone(collision._native)
            self.assertEqual(collision.build_kcl(triangles, thickness), slow)


class Heat(unittest.TestCase):
    """A made-up device: cools by `cooling` degrees a second down to `idle`."""

    def rest(self, heat, start, worked=1.0, cooling=0.5, idle=40):
        clock = [0.0]
        def sleep(seconds):
            clock[0] += seconds
        saved = handheld.temperature, handheld.time
        handheld.temperature = lambda: max(idle, start - cooling * clock[0])
        handheld.time = type('Clock', (), {'sleep': staticmethod(sleep), 'monotonic': staticmethod(lambda: clock[0])})
        try:
            heat.rest(worked)
        finally:
            handheld.temperature, handheld.time = saved
        return clock[0]

    def test_rests_grow(self):
        rests = [self.rest(handheld.Heat(), t) for t in (0, 55, 55.9, 56, 58, 60, 61, 62)]
        self.assertEqual(rests, [0, 0, 0, 0.5, 1, 2, 4, 6])

    def test_pauses_until_cool(self):
        self.assertGreaterEqual(self.rest(handheld.Heat(), 67), 6)

    def test_goes_on_where_it_never_cools(self):
        heat = handheld.Heat()
        waits = [self.rest(heat, 72, idle=72) for _ in range(20)]
        self.assertLess(sum(waits), 700)
        self.assertLessEqual(waits[-1], 6)
        for _ in range(20):
            self.rest(heat, 90, idle=90)
        self.assertEqual(handheld.PAUSE + heat.shift, 75)


if __name__ == '__main__':
    unittest.main()
