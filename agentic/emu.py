"""Drive the emulated calculator (fbctl) from Python.

    from emu import *
    with Emu(log='run.log', mhz=150) as e:
        e.put('hello.tns', '/ndless/hello.tns'); e.wait(1500)    # "Document Received", Open selected
        e.key('enter'); e.wait(2000)
        e.shot('hello.png')
        print(e.notes)        # crashes, restarts, cache mistakes: should be empty

Emulated time only passes inside wait/key/put/..., so a run repeats exactly.
Everything fbctl knows can be used with e.cmd('...'); COMMANDS.md lists it.
Needs Pillow for pictures; Syms needs arm-none-eabi-nm."""
import bisect, glob, os, re, signal, struct, subprocess, sys, time

_HERE = os.path.dirname(os.path.abspath(__file__))
FBCTL = os.environ.get('FBCTL') or next((f for f in (os.path.join(_HERE, 'fbctl'), os.path.join(_HERE, '..', 'headless', 'fbctl')) if os.path.exists(f)), 'fbctl')
RAM0, RAMN = 0x10000000, 0x4000000
NOTES = ('[CRASH', '[RESET', '[EMULATOR ERROR', '[CACHE ', '[SLEEP ', '[usb file changed')

class Ended(Exception):
    """the emulator is gone (it prints why: see the exception's text)"""

class Emu:
    """One running emulator, from the snapshot SNAP (None: a cold boot from the flash image, which
    takes a minute and has no Ndless: newcalc.py). CWD must be the directory that holds
    calc/ (snapshots remember the flash image relatively): the one this file is in.
    REAL: as fast as a real calculator, with its caches, memory and storage (measured on one).
    Without it an instruction takes one cycle, which is too fast for everything but small loops.
    MHZ: another clock than the real 396.
    PARK: every so many seconds the emulator puts a copy of itself aside, the last KEEP of them, for back(). EMU_PARK=5
    in the environment does that in every script. After the first crash or restart it goes back by itself then and writes down
    the last INSNS instructions that led there: e.way_in, the end of them, and e.way_in_file, all; see before_crash(). 0: do not."""
    def __init__(self, snap='calc/ndless_inst.snap', mhz=None, args=(), log=None, cwd=_HERE, fbctl=None, real=False, park=0, keep=4, insns=100000):
        self.log = open(log, 'w') if log else None
        self.taken = []
        rec = os.environ.get('EMU_REC')                # every command, to run a session again without its script
        park = park or float(os.environ.get('EMU_PARK', 0))
        self.rec = open(rec, 'w') if rec else None
        self.tmp = f'/tmp/_emu{os.getpid()}_{id(self) & 0xffffff:06x}'
        self.parks = [] if park else None; self.sent = []   # [(ms, how many commands it had had)...]
        self.insns, self.way_in, self.way_in_file = insns, None, None
        self.spent = []                                 # [(the same, a file that a command has read)...]
        args = (['--mhz', str(mhz)] if mhz else []) + (['--real'] if real else []) + (['--park', f'{int(park * 1000)},{keep},{self.tmp}_park'] if park else []) + list(args); self.keep = keep
        if snap and os.path.exists(snap): snap = os.path.abspath(snap)
        frm = ['--snapshot', snap] if snap else ['--boot1', 'calc/boot1.img', '--flash', 'calc/flash.img']
        self.p = subprocess.Popen([fbctl or FBCTL, *frm, '--cmds', '-', '--quiet', *args], cwd=cwd, stdin=subprocess.PIPE,
                                  stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
        self.n = 0
        self.notes = []                                 # what went wrong, in order
        self.out = []                                   # everything printed so far
    # ------------------------------------------------------------ commands
    def cmd(self, *lines):
        """run commands; returns what they printed"""
        self.n += 1
        mark = f'@@{self.n}'
        text = ''.join(l + '\n' for l in lines) + f'echo {mark}\n'
        if self.rec: self.rec.write(text); self.rec.flush()
        if self.parks is not None: self.sent += text.splitlines()
        try: self.p.stdin.write(text); self.p.stdin.flush()
        except BrokenPipeError: pass
        res = []; crash = None
        while True:
            l = self.p.stdout.readline()
            if not l: raise Ended('emulator ended: ' + ''.join(res[-30:]))
            if self.log: self.log.write(l)
            if self.parks is not None and (m := re.search(r'\[park (\d+) line (\d+) pid (\d+)\]\n', l)):
                self.parks = self.parks[1 - self.keep:] + [(int(m[1]), int(m[2]), int(m[3]))]; l = l[:m.start()]
                if not l: continue
            if l.rstrip('\n').endswith(mark):           # TI-OS's own debug output may stand before it on the line
                if len(l) > len(mark) + 1: res.append(l[:-len(mark) - 1] + '\n')
                break
            res.append(l)
            if l.startswith(NOTES): self.notes.append(l.strip())
            if crash is None and (m := re.match(r'\[(?:CRASH \d+|RESET) ([\d.]+) ms', l)): crash = float(m[1]), len(self.notes) - 1
        if self.log: self.log.flush()
        self.out += res
        if crash is not None and self.parks and self.insns and self.way_in is None:
            self.way_in = ''                            # (only once, and not for what the next lines do)
            self.before_crash(crash[0], self.insns)
            if self.way_in: self.notes[crash[1]] += f' [the instructions that led there: {self.way_in_file}]'
        return ''.join(res)
    def before_crash(self, at, n=100000, file=None):
        """The last N instructions before the first crash or restart after AT (the calculator's clock in ms, as crash notes have it): it all happens
        once more in a copy from before (PARK). In FILE, or next to the log, or in /tmp: every one with the registers it changed, and
        tasks and interrupts. Returns the last 30. explain() puts a program's function names in."""
        file = os.path.abspath(file or (self.log.name + '.insns' if self.log else f'/tmp/emu_insns_{os.getpid()}.txt'))
        start = int(at - max(20, n / 20000))            # a real calculator does more than 20000 in a ms, unless it waits
        now = self.now(); first = [p[0] for p in self.parks if p[0] < at]
        if not first: return ''
        start = max(start, first[0])
        _, r = self.back(now - start - 0.01, [f'at {start} insns {n} {file} quit'])
        m = re.search(r'\[insns: .*?\n(.*?)\[insns end\]', r, re.S)
        if m: self.way_in, self.way_in_file = m[1], file
        if m and self.log: self.log.write(m[0] + '\n')
        return m[1] if m else ''
    def back(self, ms, extra=(), more=0, limit=300):
        """The last MS ms once more (from a little earlier: the latest copy put aside before), exactly as they were, in another process: this one
        stays where it is. With the commands EXTRA first, which must not take time: traces, or "at MS COMMAND" for a later moment. Then
        MORE ms without a command. Returns where it began and what it printed; without PARK, or with nothing that old, None and ''."""
        now = self.now(); old = [p for p in self.parks or () if p[0] <= now - ms]
        if not old: return None, ''
        at, n, _ = old[-1]; out, x, c = (f'{self.tmp}_back{k}' for k in ('.out', '.extra', '.cmds'))
        if os.path.exists(out): os.unlink(out)
        with open(x, 'w') as f: f.writelines(l + '\n' for l in extra)
        with open(c, 'w') as f: f.writelines(l + '\n' for l in self.sent[n:] + [f'wait {int(more)}', 'quit'])
        with open(f'{self.tmp}_park.{at}', 'w') as f: f.write(f'{out} {x} {c}\n')
        t0 = time.time(); r = ''
        while '[quit at' not in r[-400:] and '[stuck' not in r[-6000:] and time.time() - t0 < limit:
            time.sleep(0.02)
            if os.path.exists(out):
                with open(out, errors='replace') as f: r = f.read()
        for f in (out, x, c):
            if os.path.exists(f): os.unlink(f)
        return at, ''.join(l + '\n' for l in r.split('\n') if not l.startswith(('> ', '@@')))
    def spend(self, path):
        """a command has read this file, and nobody needs it any more: it is deleted as soon as no copy to go back to is from before that"""
        self.spent.append((len(self.sent), path))
        while self.spent and self.spent[0][0] <= (self.parks[0][1] if self.parks else len(self.sent)): os.unlink(self.spent.pop(0)[1])
    def wait(self, ms): return self.cmd(f'wait {int(ms)}')
    def key(self, k, ms=None): return self.cmd(f'key {k}' + (f' {ms}' if ms else ''))
    def chord(self, mod, k): return self.cmd(f'hold {mod}', 'wait 200', f'key {k}', 'wait 200', f'release {mod}')
    def now(self):
        """emulated ms since the start of this run"""
        return int(re.search(r'\[now (\d+)\]', self.cmd('now'))[1]) / 1000.0
    def put(self, local, remote): return '[usb done 100' in self.cmd(f'put "{os.path.abspath(local)}" "{remote}"')       # REMOTE with the file name
    def get(self, remote, local): return '[usb done 100' in self.cmd(f'get "{remote}" "{os.path.abspath(local)}"')
    def snap(self, path): return 'ok' in self.cmd(f'snap {os.path.abspath(path)}')
    def meanwhile(self, on):
        """True: what follows does not wait for the computer's transfer that is running, so the calculator can be used during one (see also Mtp.begin_upload).
        False: it does again, and at once waits for the end of it"""
        return self.cmd(f'async {int(on)}')
    def busy(self): return '[busy 0]' not in self.cmd('busy')
    # ------------------------------------------------------------ memory
    def peek(self, a, n=1):
        m = re.search(r'\[peek [0-9a-f]+:([^\]]*)\]', self.cmd(f'peek {a:x} {n}'))
        v = [int(x, 16) if x[0] != '-' else None for x in m[1].split()]
        return v if n > 1 else v[0]
    def poke(self, a, v): self.cmd(f'poke {a:x} {v:x}')
    def mem(self, a, n):
        a0 = a & ~0x3ff; n0 = ((a + n + 0x3ff) & ~0x3ff) - a0
        self.cmd(f'dump {a0:x} {n0:x} {self.tmp}')
        with open(self.tmp, 'rb') as f: d = f.read()
        os.unlink(self.tmp)
        return d[a - a0:a - a0 + n]
    def peek_io(self, a):
        """an LCD controller register (0xC0000000...)"""
        return int(re.search(r'\[lcdreg [0-9a-f]+: ([0-9a-f]+)', self.cmd(f'lcdreg {a & 0xfff:x} 1'))[1], 16)
    def display_on(self): return bool(self.peek_io(0xC0000018) & 1)
    # ------------------------------------------------------------ off and asleep
    def switch_off(self):
        """Ctrl+On. Both are up again before TI-OS stops looking at the keys (0.15 s later): else it takes Ctrl for held when it wakes, and ignores the next Ctrl+On"""
        self.cmd('hold ctrl', 'wait 150', 'hold on', 'wait 100', 'release on', 'release ctrl')
    def asleep(self):
        """has TI-OS stopped the processor? (A day of `wait` takes a second then)"""
        return '[power asleep' in self.cmd('power')
    def alarm(self):
        """seconds until the clock's alarm wakes it"""
        return int(re.search(r'alarm \d in (-?\d+) s', self.cmd('power'))[1])
    # ------------------------------------------------------------ pictures
    def image(self):
        """the screen with TI-OS's pointer, as a PIL image"""
        from PIL import Image
        self.cmd(f'shot {self.tmp}.ppm')
        with Image.open(self.tmp + '.ppm') as im: im = im.convert('RGB').copy()
        os.unlink(self.tmp + '.ppm')
        return im
    def shot(self, path): self.image().save(path); return path
    # ------------------------------------------------------------ health
    def tasks(self):
        """TI-OS's Nucleus tasks: {name: (state, least free stack ever, call chain)}"""
        r = {}
        for l in self.cmd('tasks').splitlines():
            m = re.match(r'\[task (.{8}) (.*?) prio (\d+).*?least free (\d+) calls ?([0-9a-f ]*)\]', l)
            if m: r[m[1].strip()] = (m[2].strip(), int(m[4]), [int(x, 16) for x in m[5].split()])
        return r
    def heap(self):
        """walk TI-OS 6.4.0.74's heap: (what is broken or None, blocks)"""
        d = self.mem(RAM0, RAMN)
        w = lambda a: struct.unpack_from('<I', d, a - RAM0)[0] if RAM0 <= a < RAM0 + RAMN - 4 and not a & 3 else None
        pool = w(0x113260e8)
        if not pool: return 'no pool', 0
        start = at = w(pool + 0x34); n = 0
        while True:
            nx = w(at)
            if nx is None or w(nx) is None or w(nx + 4) != at: return f'heap broken after block {at:08x} (next {nx and hex(nx)})', n
            n += 1; at = nx
            if at == start: return None, n
            if n > 200000: return 'heap list does not end', n
    # TI-OS 6.4.0.74's malloc has a list of the free blocks, too (+0x34 the first, then +0x10 of each), and a lock (+0xC)
    def _pool(self):
        pool = self.peek(0x113260e8)
        for _ in range(400):
            if not self.peek(pool + 0xc): break
            self.wait(1)                                # somebody is in malloc or free
        return pool
    def free_blocks(self):
        """TI-OS's free memory: (how much there is in all, {block: its size})"""
        pool = self._pool(); first = a = self.peek(pool + 0x34); r = {}
        while True:
            nx, _, free, _, more = self.peek(a, 5)
            if free: r[a] = nx - a - 16                 # (the block at the very end is always in the list, but never free)
            a = more
            if a == first or len(r) > 20000: break
        return self.peek(pool + 0x2c), r
    def take(self, leave):
        """as a large document or game does: nearly all of TI-OS's memory is gone, LEAVE bytes remain, first of all the small free blocks. More
        calls take more; free_blocks() tells what there is; give() returns all of it"""
        total, free = self.free_blocks(); pool = self._pool()
        for a, size in sorted(free.items(), key=lambda x: -x[1]):
            more = self.peek(pool + 0x2c) - leave
            if more <= 0: break
            n = min(size, (more + 3) & ~3); nx, _, _, _, nf, pf = self.peek(a, 6); first = self.peek(pool + 0x34)
            if size >= n + 0x34 + 16:                   # it is split, as malloc does it: the rest stays free
                b = a + n + 16
                for x, v in ((b, nx), (b + 4, a), (b + 8, 1), (b + 12, pool), (b + 16, nf), (b + 20, pf), (nx + 4, b), (nf + 20, b), (pf + 16, b), (a, b), (pool + 0x2c, self.peek(pool + 0x2c) - n - 16)): self.poke(x, v)
                if first == a: self.poke(pool + 0x34, b)
            else:
                self.poke(nf + 20, pf); self.poke(pf + 16, nf); self.poke(pool + 0x2c, self.peek(pool + 0x2c) - size)
                if first == a: self.poke(pool + 0x34, nf)
            self.poke(a + 8, 0); self.taken.append(a)
        return self.peek(pool + 0x2c)
    def give(self):
        """all that take() has taken is free again"""
        for a in reversed(self.taken):
            pool = self._pool(); nx, pv = self.peek(a, 2); size = nx - a - 16; left = pv < a and self.peek(pv + 8); right = nx > a and self.peek(nx + 8); add = size
            self.poke(a + 8, 1)
            if left:                                    # it becomes a part of the free block before it
                self.poke(pv, nx); self.poke(nx + 4, pv); add += 16; a = pv
            else:
                first = self.peek(pool + 0x34); fn = self.peek(first + 16); self.poke(a + 20, first); self.poke(a + 16, fn); self.poke(fn + 20, a); self.poke(first + 16, a)
            if right:                                   # and the one behind it a part of this one
                n2 = self.peek(nx); nf, pf = self.peek(nx + 16, 2); self.poke(pf + 16, nf); self.poke(nf + 20, pf); self.poke(a, n2); self.poke(n2 + 4, a); add += 16
                if self.peek(pool + 0x34) == nx: self.poke(pool + 0x34, a)
            self.poke(pool + 0x2c, self.peek(pool + 0x2c) + add)
        self.taken = []
    def hits(self, addrs, ms):
        """how often code runs: {name: address} -> {name: times in the next MS}"""
        self.cmd(*[f'tpq {a:x} {k}' for k, a in addrs.items()], 'tpclear'); self.wait(ms)
        r = self.cmd('tpstat'); self.cmd('tpoff')
        return {k: int(m[1]) if (m := re.search(re.escape(k) + r' hits (\d+)', r)) else 0 for k in addrs}
    def who(self, ms):
        """who has the processor in the next MS: {task: percent}, "nobody" when it waits; interrupts count for the task they stop"""
        self.cmd('who'); self.wait(ms); return {k.strip(): float(v) for k, v in re.findall(r' ([^:%]{1,8}) ([\d.]+)%', self.cmd('who 0').split('changes:')[-1])}
    # ------------------------------------------------------------ the earphones on "plug audio"
    def audio(self):
        """what they have heard: packets, gaps, lost_ms, starts, stops, streaming, rate..."""
        return {k: int(v) for k, v in re.findall(r'(\w+) (\d+)', self.cmd('audio stat'))}
    # ------------------------------------------------------------ TI-OS's pointer (OS 6.4.0.74)
    def tip(self): ev = self.peek(0x113c3868 + 0x180); return tuple(self.peek(ev + 12, 2))
    def awake(self): return self.peek(0x1140a698) != 0
    # ---- a finger on the touchpad (0..2327, 0..1690; y grows towards the top edge)
    def finger(self, pts, period=16.0, lift=True, wait=True, click=(), noise=0, rng=None, delay=0.0):
        """PTS: [(ms, x, y)...], reported every PERIOD ms as the pad does it. CLICK: [(from, to)] ms with
        the pad pressed. NOISE: units a real finger trembles (1 to 8), from the random generator RNG.
        DELAY: ms before it all; commands start on a 10 ms grid, TI-OS's tick is 10.254 ms."""
        out = []; t = 0.0; k = 0; end = pts[-1][0]
        j = (lambda: rng.randint(-noise, noise)) if noise else (lambda: 0)
        cl = lambda v, hi: max(0, min(hi, int(v)))
        while t <= end + 1e-6:
            while k + 1 < len(pts) and pts[k + 1][0] < t: k += 1
            a, b = pts[k], pts[min(k + 1, len(pts) - 1)]
            f = 0 if b[0] == a[0] else min(1.0, (t - a[0]) / (b[0] - a[0]))
            d = any(c0 <= t < c1 for c0, c1 in click)
            out.append(f'pq {int((t + delay) * 1000)} {cl(a[1] + (b[1] - a[1]) * f + j(), 2327)} {cl(a[2] + (b[2] - a[2]) * f + j(), 1690)} 1 {int(d)}')
            t += period
        if lift: out.append(f'pq {int((t + delay) * 1000)} 0 0 0 0'); t += period
        self.cmd(*out, 'pstart')
        if wait: self.wait(t + delay + 5)
        return t
    def to_tick(self):
        """ms from now to TI-OS's next tick, to 0.25 ms: finger(..., delay=e.to_tick() + 3) starts 3 ms after one"""
        load, val = [int(x, 16) for x in re.search(r'\[mmio \w+:([^\]]*)\]', self.cmd('mmio 900d0000 2'))[1].split()]
        return (val + 0.5) * 16 / 32.768
    def lift(self): self.cmd('tpclear'); self.finger([(0, 1100, 800), (40, 1100, 800)])
    def stroke(self, dx, dy, ms=250, rest=0, **kw):
        """one stroke across the middle of the pad"""
        x0, y0 = 1164 - dx / 2, 845 - dy / 2
        pts = [(0, x0, y0), (ms, x0 + dx, y0 + dy)]
        if rest: pts.append((ms + rest, x0 + dx, y0 + dy))
        return self.finger(pts, **kw)
    def press(self, x=1164, y=845, ms=100):
        """press the pad: its middle clicks, its edges are the arrow keys"""
        return self.finger([(0, x, y), (120 + ms, x, y)], click=[(60, 60 + ms)])
    def wake(self):
        """TI-OS shows its hidden pointer again only for a quick stroke, which does not move it"""
        for _ in range(4):
            if self.awake(): return True
            self.stroke(320, 0, ms=110); self.wait(60)
        return self.awake()
    def move_to(self, x, y, tries=25, tol=2):
        """TI-OS's pointer to (x, y) as a person does it: strokes, looking where it went"""
        gain = 6.0
        for _ in range(tries):
            self.wake(); tx, ty = self.tip(); ex, ey = x - tx, y - ty
            if abs(ex) <= tol and abs(ey) <= tol: return True
            dx = max(-1500, min(1500, ex * gain)); dy = max(-1100, min(1100, -ey * gain))
            if abs(dx) < 90 and abs(dy) < 90:
                m = 90 / max(abs(dx), abs(dy), 1); dx *= m; dy *= m
            self.stroke(dx, dy, ms=max(180, int((abs(dx) + abs(dy)) / 5)))
            nx, ny = self.tip(); mv = abs(nx - tx) + abs(ny - ty); want = abs(ex) + abs(ey)
            gain = max(1.0, min(14.0, gain * (0.5 + 0.5 * min(3.0, want / mv)))) if mv else min(14.0, gain * 1.5)
        return False
    # ------------------------------------------------------------ the end
    def quit(self):
        try: self.p.stdin.write('quit\n'); self.p.stdin.flush(); self.p.stdin.close()
        except Exception: pass
        try: self.p.wait(10)
        except Exception: self.p.kill()
        for at, _, pid in self.parks or ():             # it has ended them itself, unless it has crashed
            try:
                with open(f'/proc/{pid}/comm') as f:
                    if 'fbctl' in f.read(): os.kill(pid, signal.SIGKILL)
            except OSError: pass
            if os.path.exists(f'{self.tmp}_park.{at}'): os.unlink(f'{self.tmp}_park.{at}')
        for f in {*[p for _, p in self.spent], *glob.glob(self.tmp + '*')}:         # (going back has written some of them again)
            if os.path.exists(f): os.unlink(f)
        if self.log: self.log.close()
    def __enter__(self): return self
    def __exit__(self, *a): self.quit()

class Syms:
    """A program that runs in the calculator: addresses of its variables and functions, from its
    ELF file (kept next to the .tns by the build) and MARKER, a text that is only in it.
    CHECK(self, base, ram): which copy to take if there are several."""
    def __init__(self, e, elf, marker, check=None):
        self.e = e; self.s = {}; code = []
        for l in subprocess.run(['arm-none-eabi-nm', elf], capture_output=True, text=True).stdout.splitlines():
            p = l.split()
            if len(p) == 3 and not p[2].startswith('$'):
                self.s.setdefault(p[2], int(p[0], 16))
                if p[1] in 'tT': code.append((int(p[0], 16) & ~1, p[2]))
        self.code = sorted(code)
        with open(elf, 'rb') as f: data = f.read()
        at = data.find(marker.encode()); va = None      # file offset -> address
        phoff, = struct.unpack_from('<I', data, 28); size, num = struct.unpack_from('<HH', data, 42)
        for i in range(num):
            t, off, v, _, fsz = struct.unpack_from('<5I', data, phoff + i * size)
            if t == 1 and off <= at < off + fsz: va = v + at - off
        if va is None: raise Exception(f'{marker!r} is not in {elf}')
        self.size = max(a for a in self.s.values())
        ram = e.mem(RAM0, RAMN); self.base = None; i = ram.find(marker.encode())
        while i >= 0 and self.base is None:
            b = RAM0 + i - va
            if check is None or check(self, b, ram): self.base = b
            i = ram.find(marker.encode(), i + 1)
        if self.base is None: raise Exception('program not found in RAM')
    def addr(self, name): return self.base + self.s[name]
    def get(self, name, off=0): a = self.addr(name) + off; return self.e.peek(a & ~3) >> (8 * (a & 3))
    def byte(self, name, off=0): return self.get(name, off) & 0xff
    def int(self, name, off=0): v = self.get(name, off); return v - (1 << 32) if v >> 31 else v
    def where(self, a):
        """an address as function+offset, or None if it is not in this program"""
        r = a - self.base
        if not 0 <= r <= self.size: return None
        i = bisect.bisect_right(self.code, (r, '\x7f')) - 1
        return f'{self.code[i][1]}+0x{r - self.code[i][0]:x}' if i >= 0 else None

def explain(note, *programs):
    """a crash or cache note with the addresses inside PROGRAMS (Syms) as function names"""
    def name(m):
        for p in programs:
            w = p.where(int(m[0], 16))
            if w: return f'{m[0]}<{w}>'
        return m[0]
    return re.sub(r'\b1[0-3][0-9a-f]{6}\b', name, note)

def sheet(ims, path, cols=4):
    """several screens in one picture"""
    from PIL import Image
    w = Image.new('RGB', (cols * 324, (len(ims) + cols - 1) // cols * 244), (255, 0, 255))
    for i, m in enumerate(ims): w.paste(m, (i % cols * 324, i // cols * 244))
    w.save(path)
    return path
