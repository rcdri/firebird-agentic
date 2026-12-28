#!/usr/bin/env python3
"""A factory-new calculator with Ndless on it, as a snapshot: newcalc.py [--synaptics] [--put LOCAL REMOTE]... OUT.snap
  --synaptics   the touchpad of CX IIs before hardware revision AK, which has another driver in TI-OS;
                calc/ndless_inst.snap has the CapTIvate pad of later ones. Snapshots remember it.
  --put         copy this first, before Ndless is there. Programs in /ndless/startup are then started by Ndless itself, in its
                order and at its moment, as on a real calculator: "--put my.tns /ndless/startup/my.tns"
Cold boot, first-run setup and Ndless's installer: about 10 seconds."""
import os, sys
from emu import *

def open_installer(e):
    """Ndless's installer has just been copied, "Document Received" is up: open it, until it says "Press any key to start installation".
    On a full calculator TI-OS takes more than 5 s for that, and a key pressed earlier is lost."""
    e.key('enter')
    for _ in range(240):
        e.wait(250); im = e.image()
        if sum(1 for y in range(208, 236, 2) for x in range(60, 260, 2) if (p := im.getpixel((x, y)))[0] > 170 and p[1] > 170 and p[2] < 90) > 20: e.wait(1000); return True
    return False
def new_calculator(out, synaptics=False, log=None, files=()):
    """FILES: [(local, remote)], what --put does; their folders are made"""
    here = os.path.dirname(os.path.abspath(__file__))
    with Emu(None, args=['--synaptics'] if synaptics else [], log=log) as e:
        e.wait(20000)
        for _ in range(3): e.key('enter'); e.wait(3000)                          # language, font size, welcome
        e.cmd('mkdir /ndless')
        for f, to in files:
            for k in range(2, to.count('/') + 1): e.cmd('mkdir "' + '/'.join(to.split('/')[:k]) + '"')
            if not e.put(f, to): return 'cannot copy ' + f
            e.wait(500)
        for f in ('ndless_resources.tns', 'ndless_installer_4.5.5-6.2.0-6.4.0.tns'):
            if not e.put(os.path.join(here, f), '/ndless/' + f): return 'cannot copy ' + f
            e.wait(2500)
        if not open_installer(e): return "Ndless's installer does not open"
        e.key('enter')
        for _ in range(60):
            e.wait(500); im = e.image()
            if sum(1 for y in range(208, 236) for x in range(60, 260) if (p := im.getpixel((x, y)))[1] > 150 and p[0] < 110 and p[2] < 110) >= 100: break
        else: return 'Ndless does not say that it is installed'
        e.wait(3000); e.cmd('unplug'); e.wait(1500); e.key('esc'); e.wait(1000); e.key('on'); e.wait(1500)          # Esc: TI-OS may have opened the first one again
        if e.peek(0x11439cb0) != (0x10c4e4c0 if synaptics else 0x10c4e2e8): return 'the other touchpad'       # its driver's speed tables
        if e.notes: return e.notes[0]
        return None if e.snap(out) else 'cannot write ' + out

if __name__ == '__main__':
    a, put = sys.argv[1:], []
    while '--put' in a[:-2]: k = a.index('--put'); put.append((a[k + 1], a[k + 2])); del a[k:k + 3]
    syn = '--synaptics' in a; a = [x for x in a if x != '--synaptics']
    if len(a) != 1 or a[0].startswith('-'): sys.exit(__doc__)
    bad = new_calculator(os.path.abspath(a[0]), syn, files=put); print(bad or 'ok'); sys.exit(bool(bad))
