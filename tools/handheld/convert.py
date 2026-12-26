#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# GalaxyQuest Handheld: see LICENSE and THIRD_PARTY_NOTICES.md.
"""Converts a Super Mario Galaxy disc image on the handheld itself.

  convert.py [--check] <port folder> [folder to look for the disc image in]...

--check only looks whether it can start: the disc image is there and can be
read, and the card has the space.

The same conversion as tools/cook/cook.py, without the movies, but straight
from an RVZ or WIA image: nothing is extracted to the card first.

The result is built in <port>/.converting and only moved to <port>/data once
every file is there, so the game never finds half a conversion.  A stopped
run (power, full card, Quit) goes on where it was: progress.txt lists the
files that are known to be on the card.  The disc image is only read.

Prints progress for PortMaster's patcher; what goes wrong is one line that
starts with "ERROR: ".  Standard library only, Python 3.8 or newer.
"""
import collections
import errno
import fcntl
import glob
import json
import os
import shutil
import signal
import sys
import time
import traceback

HERE = os.path.dirname(os.path.abspath(__file__))
# In the port the converter's modules are beside this file, in the source one folder up.
TOOLS = HERE if os.path.isdir(os.path.join(HERE, 'cook')) else os.path.dirname(HERE)
sys.dont_write_bytecode = True
sys.path.insert(0, TOOLS)
sys.path.insert(0, os.path.join(TOOLS, 'cook'))

try:
    import ctypes
    import hashlib

    import cook
    import rarc
except ImportError as e:
    print("ERROR: This device's Python cannot run the converter (%s). Convert the game on a PC instead: see the README." % e)
    sys.exit(1)

VERSION = 1               # raise it when the same disc converts to something else
SPACE = 1400 * 1000 ** 2  # the converted game without movies is 1.1 GB, plus what small files waste on a card
BLOCK = 1 << 20
SAVE_SECONDS = 10         # how much work a power cut may cost
WORKERS = 2               # a third one mostly makes heat
# Degrees C: how long a worker rests after a second or so of work, as a share
# of that time. From PAUSE on all of them stop until it is RESUME.
RESTS = ((62, 6), (61, 4), (60, 2), (58, 1), (56, 0.5))
PAUSE, RESUME = 63, 60
STEP = 1.0                # seconds of work between two looks at the temperature
# How long a byte takes, for a percentage that goes up evenly. Every file also
# takes as long as SMALL bytes, however small it is.
COST = {'archive': 7, 'file': 1, 'thp': 1, 'copy': 1}
SMALL = 30000
READABLE = ('.rvz', '.wia')
OTHER = ('.iso', '.wbfs', '.gcz', '.ciso')
HOW_TO = 'On a PC, open Dolphin, right-click the game, choose Convert File, pick the format RVZ and copy that file to %s.'


class Problem(Exception):
    """str() is a sentence for the player."""


def fault(what, error):
    """The sentence for an error that is the converter's own."""
    return '%s failed (%s). This is a fault in the converter, not your disc. Please report it with smgalaxy/convert.log.' % (what, error)


# ---------------------------------------------------------------------------
# The disc image
# ---------------------------------------------------------------------------
def load_native():
    machine = os.uname().machine
    names = [os.environ.get('GALAXY_CONVERT_LIB'), os.path.join(HERE, 'galaxy-convert.%s.so' % machine)]
    for name in names:
        if name and os.path.isfile(name):
            break
    else:
        raise Problem('This device (%s) cannot convert the game. Convert it on a PC instead: see the README.' % machine)
    lib = ctypes.CDLL(name)
    text, size, handle, u64 = ctypes.c_char_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_uint64
    for function, result, arguments in (
            ('gq_open', ctypes.c_int, (text, ctypes.POINTER(handle), text, size)),
            ('gq_header', ctypes.c_int, (handle, text, text, size)),
            ('gq_fst_size', size, (handle,)), ('gq_fst', None, (handle, text)),
            ('gq_dol_size', size, (handle,)), ('gq_dol', None, (handle, text)),
            ('gq_entries', ctypes.c_uint32, (handle,)),
            ('gq_entry', ctypes.c_int, (handle, ctypes.c_uint32, text, size, ctypes.POINTER(u64), ctypes.POINTER(u64),
                                        ctypes.POINTER(ctypes.c_int), text, size)),
            ('gq_read', ctypes.c_int, (handle, u64, text, size, text, size))):
        getattr(lib, function).restype = result
        getattr(lib, function).argtypes = arguments
    rarc.use_native(name)
    cook.collision.use_native(lib)
    return lib


class Disc:
    def __init__(self, lib, path):
        self.lib = lib
        self.error = ctypes.create_string_buffer(512)
        self.game = ctypes.c_void_p()
        self._check(lib.gq_open(os.fsencode(path), ctypes.byref(self.game), self.error, 512))

    def _check(self, result):
        if result:
            raise Problem('The disc image cannot be read: %s.' % self.error.value.decode('utf-8', 'replace').rstrip('.'))

    def header(self):
        out = ctypes.create_string_buffer(8)
        self._check(self.lib.gq_header(self.game, out, self.error, 512))
        return out.raw

    def _whole(self, name):
        out = ctypes.create_string_buffer(getattr(self.lib, name + '_size')(self.game))
        getattr(self.lib, name)(self.game, out)
        return out.raw

    def fst(self):
        return self._whole('gq_fst')

    def dol(self):
        return self._whole('gq_dol')

    def files(self):
        """(path relative to files/, offset, size) of every file."""
        path = ctypes.create_string_buffer(4200)
        offset, size, directory = ctypes.c_uint64(), ctypes.c_uint64(), ctypes.c_int()
        out = []
        for i in range(1, self.lib.gq_entries(self.game)):
            self._check(self.lib.gq_entry(self.game, i, path, len(path), ctypes.byref(offset), ctypes.byref(size),
                                          ctypes.byref(directory), self.error, 512))
            if not directory.value:
                out.append((path.value.decode('ascii').lstrip('/'), offset.value, size.value))
        return out

    def read(self, offset, size):
        out = ctypes.create_string_buffer(max(size, 1))
        self._check(self.lib.gq_read(self.game, offset, out, size, self.error, 512))
        return out.raw[:size]


def disc_id(path):
    """The game ID in a disc image of any kind, '' if it cannot be told."""
    at = {'.rvz': 0x58, '.wia': 0x58, '.iso': 0, '.wbfs': 0x200, '.ciso': 0x8000}.get(os.path.splitext(path)[1].lower())
    if at is None:
        return ''
    try:
        with open(path, 'rb') as fh:
            fh.seek(at)
            raw = fh.read(6)
    except OSError:
        return ''
    return raw.decode('ascii') if len(raw) == 6 and raw.isalnum() else ''


def find_disc(folders):
    """The first Super Mario Galaxy image that can be read. folders[0] is the
    port's own: whatever lies there is meant for it."""
    wrong, unreadable = None, None
    for folder in folders:
        try:
            names = sorted(os.listdir(folder))
        except OSError:
            continue
        for name in names:
            path = os.path.join(folder, name)
            ext = os.path.splitext(name)[1].lower()
            if name.startswith('.') or ext not in READABLE + OTHER or not os.path.isfile(path):
                continue
            ours = disc_id(path).startswith('RMG')
            if ours and ext in READABLE:
                return path
            if ours or (folder == folders[0] and ext in OTHER):
                unreadable = unreadable or name
            elif folder == folders[0]:
                wrong = wrong or name
    here = 'ports/smgalaxy/disc'
    if unreadable:
        raise Problem('%s cannot be converted on the handheld, only an RVZ file can. ' % unreadable + HOW_TO % here)
    if wrong:
        raise Problem('%s is not Super Mario Galaxy, or the file is incomplete. Put an RVZ of your own disc in %s.' % (wrong, here))
    raise Problem('No disc image found. Put an RVZ of your own Super Mario Galaxy disc in %s and start the game again.' % here)


# ---------------------------------------------------------------------------
# Converting: worker processes
# ---------------------------------------------------------------------------
def temperature():
    """The hottest sensor in degrees C, 0 if there is none."""
    top = 0
    for path in glob.glob('/sys/class/thermal/thermal_zone*/temp'):
        try:
            with open(path) as fh:
                top = max(top, int(fh.read()) / 1000)
        except (OSError, ValueError):
            pass
    return top if top < 150 else 0


class Heat:
    """Keeps the device from getting hot, one per worker. A timer calls rest()
    during the work: a big file takes far too long to rest only after it."""

    def __init__(self, pausing=lambda: None):
        self.pausing = pausing  # called when a pause begins
        self.shift = 0  # added to every limit, on a device that is warm by nature
        self.rested = 0.0  # seconds, all rests together
        self.since = 0.0

    def start(self):
        signal.signal(signal.SIGALRM, self._alarm)
        signal.siginterrupt(signal.SIGALRM, False)  # reads in the native code go on by themselves
        self.since = time.monotonic()
        signal.setitimer(signal.ITIMER_REAL, STEP)

    def after_file(self):
        """Makes up for a timer that does not go off."""
        if time.monotonic() - self.since > 2 * STEP:
            self._alarm()

    def _alarm(self, *_):
        before = time.monotonic()
        self.rest(before - self.since)
        self.since = time.monotonic()
        self.rested += self.since - before
        signal.setitimer(signal.ITIMER_REAL, STEP)

    def rest(self, worked):
        """Called after `worked` seconds of work."""
        now = temperature() - self.shift
        if now < PAUSE:
            for limit, share in RESTS:
                if now >= limit:
                    time.sleep(min(worked * share, 30))
                    break
            return
        self.pausing()
        lowest, since = now, time.monotonic()
        while now > RESUME:
            time.sleep(2)
            now = temperature() - self.shift
            if now <= lowest - 1:
                lowest, since = now, time.monotonic()
            elif time.monotonic() - since > 90:
                # Nothing runs and it does not cool down: waiting is no use. Never past 75 C.
                self.shift = min(self.shift + 2, 75 - PAUSE)
                return


def convert_file(disc, job, out_dir):
    """Returns (bytes written, counts, notes)."""
    path, offset, size, mode = job
    dst = os.path.join(out_dir, 'files', path)
    stats, notes = collections.Counter(), []
    cook.clear_warnings()
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(dst + '.tmp', 'wb') as fh:
        if mode == 'archive':
            fh.write(cook.cook_archive('files/' + path, disc.read(offset, size), stats, notes))
        elif mode == 'file':
            fh.write(cook.cook_blob('files/' + path, bytearray(disc.read(offset, size)), stats))
        else:
            for at in range(0, size, BLOCK):
                fh.write(disc.read(offset + at, min(BLOCK, size - at)))
            stats['copied'] += 1
        written = fh.tell()
    os.replace(dst + '.tmp', dst)
    return written, stats, notes + cook.warnings()


def worker(lib, image, jobs, out_dir, todo, results):
    """Takes job numbers from the pipe `todo` until it is empty and writes a
    line per job to the pipe `results`. A line is written in one piece, since
    it is shorter than PIPE_BUF."""
    disc = Disc(lib, image)  # a reader of its own: the file position and cache are not shared
    heat = Heat(lambda: os.write(results, b'{"pause": 1}\n'))
    heat.start()
    told = 0.0
    while True:
        number = os.read(todo, 4)
        if len(number) < 4:
            return
        index = int.from_bytes(number, 'little')
        started, rested = time.monotonic(), heat.rested
        try:
            written, stats, notes = convert_file(disc, jobs[index], out_dir)
            line = {'job': index, 'size': written, 'stats': stats, 'notes': [ascii(n)[1:200] for n in notes[:5]]}
        except MemoryError:
            os._exit(1)  # as if the system had stopped it: done again alone
        except Exception as e:
            line = {'job': index, 'error': (str(e) if isinstance(e, Problem) else ascii(e))[:600],
                    'trace': '' if isinstance(e, Problem) else ascii(traceback.format_exc()[-1500:])[:2000],
                    'fault': not isinstance(e, (Problem, OSError)), 'errno': getattr(e, 'errno', None)}
        line['worked'] = time.monotonic() - started - (heat.rested - rested)
        line['rested'], told = heat.rested - told, heat.rested
        os.write(results, (json.dumps(line) + '\n').encode())
        heat.after_file()


def run(lib, image, jobs, numbers, out_dir, workers, finished):
    """Converts jobs[n] for every n of numbers; finished(line) is called for
    each. Returns the numbers no worker answered for (one was killed)."""
    missing = set(numbers)
    said = -60.0
    todo_out, todo_in = os.pipe()
    results_out, results_in = os.pipe()
    pids = []
    try:
        for _ in range(workers):
            pid = os.fork()
            if pid == 0:
                status = 1
                try:
                    signal.signal(signal.SIGTERM, signal.SIG_DFL)
                    ctypes.CDLL(None).prctl(1, signal.SIGKILL, 0, 0, 0)  # PR_SET_PDEATHSIG: not one rests on without the parent
                    os.close(todo_in)
                    os.close(results_out)
                    worker(lib, image, jobs, out_dir, todo_out, results_in)
                    status = 0
                except BrokenPipeError:  # the parent is gone
                    pass
                except BaseException as e:
                    os.write(2, ('worker: %r\n' % e).encode())
                finally:
                    os._exit(status)
            pids.append(pid)
        os.close(todo_out)
        os.close(results_in)
        todo_out = results_in = -1
        try:
            for n in numbers:  # four bytes at a time: no worker ever reads half a number
                os.write(todo_in, n.to_bytes(4, 'little'))
        except BrokenPipeError:  # every worker died
            pass
        os.close(todo_in)
        todo_in = -1
        with os.fdopen(results_out, 'r') as lines:
            results_out = -1
            for text in lines:
                line = json.loads(text)
                if 'pause' in line:
                    if time.monotonic() > said + 60:
                        print('Letting the device cool down. It goes on by itself.')
                        said = time.monotonic()
                    continue
                missing.discard(line['job'])
                finished(line)
    finally:
        for fd in (todo_out, todo_in, results_out, results_in):
            if fd >= 0:
                os.close(fd)
        if missing:
            for pid in pids:
                try:
                    os.kill(pid, signal.SIGTERM)
                except OSError:
                    pass
        for pid in pids:
            os.waitpid(pid, 0)
    return sorted(missing)


# ---------------------------------------------------------------------------
# What is on the card
# ---------------------------------------------------------------------------
class Progress:
    """progress.txt: the disc and converter it belongs to, then a line "size
    path" per converted file, added once the card has the file."""

    def __init__(self, work, key):
        self.work, self.path = work, os.path.join(work, 'progress.txt')
        self.done, self.waiting = {}, []
        self.saved = time.monotonic()
        try:
            with open(self.path, encoding='ascii', errors='replace') as fh:
                lines = fh.read().split('\n')
        except OSError:
            lines = ['']
        if lines[0] != key:
            for name in os.listdir(work):  # of another disc or an older converter
                path = os.path.join(work, name)
                if os.path.isdir(path):
                    shutil.rmtree(path)
                elif name != 'lock':
                    os.remove(path)
            self._append(key + '\n', 'w')
            return
        for line in lines[1:-1]:  # the last one has no line end: cut off, or empty
            size, _, path = line.partition(' ')
            if size.isdigit() and self._size(path) == int(size):
                self.done[path] = int(size)
        self._append('\n')  # ends a line that was cut off

    def _size(self, path):
        try:
            return os.path.getsize(os.path.join(self.work, 'files', path))
        except OSError:
            return -1

    def _append(self, text, mode='a'):
        with open(self.path, mode, encoding='ascii') as fh:
            fh.write(text)
            fh.flush()
            os.fsync(fh.fileno())

    def add(self, path, size):
        self.done[path] = size
        self.waiting.append('%d %s\n' % (size, path))
        if time.monotonic() - self.saved > SAVE_SECONDS:
            self.save()

    def save(self):
        if self.waiting:
            os.sync()  # first the files, then the lines that promise them
            self._append(''.join(self.waiting))
            self.waiting = []
        self.saved = time.monotonic()

    def lost(self):
        return [path for path, size in self.done.items() if self._size(path) != size]


def move_in(port, work, lock):
    """Moves a complete conversion to data/. sys goes last: without it the
    launcher starts no game, but this again."""
    data = os.path.join(port, 'data')
    os.makedirs(data, exist_ok=True)
    for name in ('files', 'sys'):
        src, dst = os.path.join(work, name), os.path.join(data, name)
        if os.path.isdir(src):
            if os.path.isdir(dst):
                os.rmdir(dst)  # check_data() saw to it that it is empty
            os.rename(src, dst)
            os.sync()
    lock.close()
    # The game is in place, so nothing here may fail any more. On a FUSE card
    # (Knulli) a file that was open a moment ago keeps its folder from going.
    for _ in range(10):
        shutil.rmtree(work, ignore_errors=True)
        if not os.path.exists(work):
            break
        time.sleep(0.2)
    os.sync()


def check_data(port):
    for name in ('files', 'sys'):
        path = os.path.join(port, 'data', name)
        if os.path.isdir(path) and os.listdir(path):
            raise Problem('ports/smgalaxy/data already has a %s folder, but not a complete converted game. '
                          'Delete the files and sys folders in it and start the game again.' % name)


class Clock:
    """How far the conversion is, and what took how long. An archive takes much
    longer than a file of the same size that is only copied. No time left: how
    much the device has to rest later on cannot be told early enough."""

    def __init__(self, jobs, done):
        self.total = sum((job[2] + SMALL) * COST[job[3]] for job in jobs) or 1
        self.left = collections.Counter()  # bytes, SMALL included, by mode; so is self.done
        for path, _, size, mode in jobs:
            if path not in done:
                self.left[mode] += size + SMALL
        self.files, self.done, self.worked = collections.Counter(), collections.Counter(), collections.Counter()
        self.rested = 0.0
        self.started = time.monotonic()

    def add(self, job, line):
        _, _, size, mode = job
        self.left[mode] -= size + SMALL
        self.done[mode] += size + SMALL
        self.files[mode] += 1
        self.worked[mode] += line['worked']
        self.rested += line['rested']

    def percent(self):
        return 100 - -(-sum(size * COST[mode] for mode, size in self.left.items()) * 100 // self.total)


def convert(port, folders, only_check=False):
    work = os.path.join(port, '.converting')
    os.makedirs(work, exist_ok=True)
    lock = open(os.path.join(work, 'lock'), 'w')
    try:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
    except OSError as e:
        if e.errno in (errno.EAGAIN, errno.EACCES):
            raise Problem('The game is still being converted. Wait a few minutes and start it again.')
    complete = os.path.join(work, 'complete')
    if os.path.exists(complete):  # stopped while it was being moved
        if not only_check:
            move_in(port, work, lock)
        return
    check_data(port)

    image = find_disc(folders)
    print('Reading %s' % os.path.basename(image))
    lib = load_native()
    disc = Disc(lib, image)
    header = disc.header()
    fst = disc.fst()
    jobs = []
    for path, offset, size in disc.files():
        if path.split('/')[0] != 'MovieData':
            jobs.append((path, offset, size, cook.job_mode(path)))
    jobs.sort(key=lambda job: job[1])  # neighbours on the disc share compressed blocks
    key = 'converter %d, disc %s-%d-%d, %s' % (VERSION, header[:6].decode('ascii', 'replace'), header[6], header[7],
                                               hashlib.sha1(fst).hexdigest())
    progress = Progress(work, key)
    if progress.done and not only_check:
        print('Going on where it stopped: %d files are done.' % len(progress.done))

    free = shutil.disk_usage(work).free
    need = SPACE - sum(progress.done.values())
    if free < need:
        raise Problem('The SD card needs %.1f GB more free space to convert the game.' % ((need - free) / 1e9 + 0.05))
    if only_check:
        return
    print('Disc %s, %d files' % (header[:6].decode('ascii', 'replace'), len(jobs)))

    os.makedirs(os.path.join(work, 'sys'), exist_ok=True)
    with open(os.path.join(work, 'sys', 'fst.bin'), 'wb') as fh:
        fh.write(fst)
    if cook.cook_dol(disc.dol(), 'main.dol', work):
        raise Problem('This disc image is not a Super Mario Galaxy disc this port knows.')

    numbers = [n for n, job in enumerate(jobs) if job[0] not in progress.done]
    clock, shown = Clock(jobs, progress.done), [-1]
    stats, notes = collections.Counter(), collections.Counter()

    def finished(line):
        path = jobs[line['job']][0]
        if 'error' in line:
            if line['errno'] == errno.ENOSPC:
                raise Problem('The SD card is full. Free some space and start the game again: it goes on where it stopped.')
            print('%s: %s' % (path, line['error']))
            if line['trace']:
                print(line['trace'])
            if line['fault']:
                raise Problem(fault('Converting ' + path, line['error'][:120]))
            raise Problem('%s could not be converted. The disc image may be damaged. Details are in smgalaxy/convert.log.' % path)
        progress.add(path, line['size'])
        stats.update(line['stats'])
        notes.update(line['notes'])
        clock.add(jobs[line['job']], line)
        percent = clock.percent()
        if percent != shown[0]:
            shown[0] = percent
            print('Converting the game: %d%%' % percent)

    try:
        workers = max(1, min((os.cpu_count() or 1) - 1, WORKERS))  # one core stays free for the screen
        numbers = run(lib, image, jobs, numbers, work, workers, finished) if numbers else []
        if numbers:
            print('A worker was stopped; doing %d files one at a time.' % len(numbers))
            numbers = run(lib, image, jobs, numbers, work, 1, finished)
        if numbers:
            raise Problem('The device ran out of memory. Restart it and start the game again: it goes on where it stopped.')
    finally:
        progress.save()
    for path in progress.lost():
        raise Problem('%s is not on the SD card as it was written. The card may be failing.' % path)
    for kind, count in sorted(stats.items()):
        print('  %-24s %6d' % (kind, count))
    for note, count in notes.most_common(20):
        print('note (%dx): %s' % (count, note))
    for mode in sorted(clock.files):
        print('  %-8s %5d files, %5d MB, %5d seconds of work' % (mode, clock.files[mode], (clock.done[mode] - clock.files[mode] * SMALL) // 1000 ** 2,
                                                                 clock.worked[mode]))
    print('  rests    %d seconds, %d workers' % (clock.rested, workers))
    print('Converted %d files (%d MB) in %d minutes.' % (len(jobs), sum(progress.done.values()) // 1000 ** 2,
                                                         round((time.monotonic() - clock.started) / 60)))
    os.sync()
    with open(complete, 'w') as fh:
        os.fsync(fh.fileno())
    os.sync()
    move_in(port, work, lock)


def main():
    sys.stdout.reconfigure(line_buffering=True, errors='backslashreplace')
    only_check = sys.argv[1:2] == ['--check']
    folders = sys.argv[2 if only_check else 1:]
    if not folders:
        print(__doc__)
        return 2
    port = os.path.abspath(folders.pop(0))
    # A program started by an SDL one (PortMaster's patcher) can have these
    # blocked: no timer would go off and no worker could be told to stop.
    signal.pthread_sigmask(signal.SIG_UNBLOCK, [signal.SIGALRM, signal.SIGTERM])
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
    try:
        convert(port, [os.path.join(port, 'disc')] + folders, only_check)
    except Problem as e:
        print('ERROR: %s' % e)
        return 1
    except BrokenPipeError:  # the screen that showed the progress was closed
        os.dup2(os.open(os.devnull, os.O_WRONLY), 1)
        return 1
    except OSError as e:
        if e.errno == errno.ENOSPC:
            print('ERROR: The SD card is full. Free some space and start the game again: it goes on where it stopped.')
        else:
            print('ERROR: %s' % e)
        return 1
    except Exception as e:
        traceback.print_exc(file=sys.stdout)
        print('ERROR: ' + fault('The conversion', ascii(e)[:120]))
        return 1
    if not only_check:
        print('Done. You can delete the disc image from the SD card now.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
