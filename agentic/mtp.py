"""A computer on a program's own USB interface that speaks MTP (nDrive does), on an Emu:

    e.cmd('plug none', 'portoff', 'ls /')         # nothing in the port, then a computer
    m = Mtp(e); m.open()
    docs = m.ls()['documents'][0]                 # {name: (handle, size, is_folder)}
    m.upload(docs, 'song.mp3', data); m.download(h); m.delete(h); m.move(h, m.mkdir(docs, 'new'))
    m.begin_upload(docs, 'song.mp3', data); ...use the calculator...; m.end()     # or begin_download(h)
    e.cmd('msc unplug', 'msc off')"""
import os, struct
STORAGE, ALL = 0x00010001, 0xffffffff
class Mtp:
    def __init__(self, e):
        self.e = e; self.tid = 0; self.w = e.tmp + '_mtp'
        e.cmd('msc attach3'); e.wait(500)
    def _in(self):
        p = self.w + '.in'
        if os.path.exists(p): os.unlink(p)
        self.e.cmd('msc in ' + p)
        if not os.path.exists(p): return b''
        with open(p, 'rb') as f: d = f.read()
        os.unlink(p); return d
    def _out(self, d):
        p = f'{self.w}{self.e.n}.out'                           # (a name of its own: going back in time, the computer sends the same once more)
        with open(p, 'wb') as f: f.write(d)
        self.e.cmd('msc out ' + p); self.e.spend(p)
    def op(self, op, params=(), data=None, data_in=False):
        """one operation: (response code, its parameters, data that came back)"""
        self.tid += 1; p = list(params)
        self._out(struct.pack('<IHHI%dI' % len(p), 12 + 4 * len(p), 1, op, self.tid, *p))
        if data is not None: self._out(struct.pack('<IHHI', 12 + len(data), 2, op, self.tid) + data)
        r = self._in(); payload = None
        if data_in and len(r) >= 12 and struct.unpack_from('<H', r, 4)[0] == 2: payload = r[12:]; r = self._in()
        if len(r) < 12 or struct.unpack_from('<H', r, 4)[0] != 3: return 0, [], payload
        return struct.unpack_from('<H', r, 6)[0], list(struct.unpack_from('<%dI' % ((struct.unpack_from('<I', r)[0] - 12) // 4), r, 12)), payload
    @staticmethod
    def pstr(s): u = s.encode('utf-16-le') + b'\0\0'; return bytes([len(u) // 2]) + u
    def open(self): return self.op(0x1002, (1,))[0] in (0x2001, 0x201e)
    def ls(self, parent=ALL):
        rc, _, d = self.op(0x1007, (STORAGE, 0, parent), data_in=True); out = {}
        if rc != 0x2001: return None
        for h in struct.unpack_from('<%dI' % struct.unpack_from('<I', d)[0], d, 4):
            rc, _, i = self.op(0x1008, (h,), data_in=True)
            if rc == 0x2001: n = i[52]; out[i[53:53 + 2 * n].decode('utf-16-le').rstrip('\0')] = (h, struct.unpack_from('<I', i, 8)[0], struct.unpack_from('<H', i, 4)[0] == 0x3001)
        return out
    def upload(self, parent, name, content):
        info = struct.pack('<IHHIHIIIIIIIHII', STORAGE, 0x3000, 0, len(content), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) + self.pstr(name) + b'\0\0\0'
        rc = self.op(0x100c, (STORAGE, parent), data=info)[0]
        return rc if rc != 0x2001 else self.op(0x100d, (), data=content)[0]
    def begin_upload(self, parent, name, content):
        """the same, but the calculator can be used while CONTENT is on its way: e.busy() tells whether it still is, end() waits and gives the answer"""
        info = struct.pack('<IHHIHIIIIIIIHII', STORAGE, 0x3000, 0, len(content), 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0) + self.pstr(name) + b'\0\0\0'
        rc = self.op(0x100c, (STORAGE, parent), data=info)[0]
        if rc != 0x2001: return rc
        self.tid += 1; self._out(struct.pack('<IHHI', 12, 1, 0x100d, self.tid)); self.e.meanwhile(True); self._out(struct.pack('<IHHI', 12 + len(content), 2, 0x100d, self.tid) + content); self.down = None; return rc
    def begin_download(self, h):
        self.tid += 1; self._out(struct.pack('<IHHII', 16, 1, 0x1009, self.tid, h)); self.down = self.w + '.down'; self.e.meanwhile(True); self.e.cmd('msc in ' + self.down)
    def end(self):
        """(response code, what came down)"""
        self.e.meanwhile(False); self.e.cmd('busy'); d = None
        if self.down:
            with open(self.down, 'rb') as f: d = f.read()[12:]
            os.unlink(self.down)
        r = self._in(); return struct.unpack_from('<H', r, 6)[0] if len(r) >= 12 else 0, d
    def delete(self, h): return self.op(0x100b, (h, 0))[0]
    def mkdir(self, parent, name):
        """a new folder's handle, or 0"""
        rc, p, _ = self.op(0x100c, (STORAGE, parent), data=struct.pack('<IHHIHIIIIIIIHII', STORAGE, 0x3001, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0) + self.pstr(name) + b'\0\0\0'); return p[2] if rc == 0x2001 and len(p) > 2 else 0
    def move(self, h, parent): return self.op(0x1019, (h, STORAGE, parent))[0]
    def download(self, h): return self.op(0x1009, (h,), data_in=True)[2]
