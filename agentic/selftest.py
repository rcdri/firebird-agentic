#!/usr/bin/env python3
"""Is the emulator in working order? Files, keys, pictures, the touchpad, TI-OS's tasks and heap, an
Ndless program, the cache check, snapshots, little memory, a computer's requests, the clock, sleep, cables, going back in time, the processor's arithmetic and
its real speed, a cold boot. About 30 s."""
import os, re, tempfile
from emu import *
bad = 0
def ok(fact, what):
    global bad
    bad += not fact; print('ok  ' if fact else 'FAIL', what)
d = tempfile.mkdtemp(); here = os.path.dirname(os.path.abspath(__file__))
with Emu(log=os.path.join(d, 'log')) as e:
    e.wait(1000); home = e.image(); ok(home.size == (320, 240) and len(home.getcolors(76800)) > 20, "TI-OS's home screen")
    ok(e.put(os.path.join(here, 'cachetest.tns'), '/ndless/cachetest.tns'), 'a file goes to the calculator'); e.wait(1500); e.key('enter'); e.wait(3000); a = e.image(); ok(a.tobytes() != home.tobytes() and not e.notes, 'an Ndless program runs')
    e.key('enter'); e.wait(1500); ok(len(e.notes) == 1 and 'runs code at' in e.notes[0], 'its deliberate cache mistake is reported'); e.key('enter'); e.wait(500); e.notes.clear()
    ok(e.get('/ndless/cachetest.tns', d + '/back') and open(d + '/back', 'rb').read() == open(os.path.join(here, 'cachetest.tns'), 'rb').read(), 'and comes back')
    e.cmd('unplug'); e.wait(1000); e.key('on'); e.wait(1500); ok(e.move_to(200, 100), "a finger moves TI-OS's pointer")
    e.cmd('hold right'); e.wait(100); a = e.peek(0x1144dcbc), e.peek(0x1144e1ec); e.cmd('release right'); e.wait(60); ok(a == (1, 1) and e.peek(0x1144dcbc) == 0, 'an arrow key is the pad pressed at its edge, and the finger leaves it again'); t = e.tasks(); ok('gui' in t and len(t) > 20, f'{len(t)} tasks')
    b, n = e.heap(); ok(b is None and n > 50, 'the heap is sound'); ok(e.snap(d + '/s.snap'), 'a snapshot is written'); tip = e.tip(); ok(not e.notes, 'no crashes')
with Emu(d + '/s.snap') as e: e.wait(100); ok(e.tip() == tip, 'and read back')
with Emu() as e:
    e.wait(500); n = e.free_blocks()[0]; e.take(600000); few = e.free_blocks()[0]; e.give(); ok(few <= 600000 < n and abs(e.free_blocks()[0] - n) < 65536 and e.heap()[0] is None, "TI-OS's memory is taken away and given back")
    r = e.cmd('ls /', 'msc ctrl 80 6 100 0 12', 'msc ctrl 21 64 0 1 6'); ok('[ctrl st=0 len=18 12010002' in r and '[ctrl st=1 ' in r, 'a computer asks for the device descriptor, and is refused what TI-OS does not know')
    a = re.findall(r'\[rtc (\d+)\]', e.cmd('rtc set +0', 'rtc set +3600')); ok(len(a) == 2 and int(a[1]) - int(a[0]) == 3600, 'somebody sets its clock')
with Emu(real=True) as e:
    e.wait(1000); e.switch_off(); e.wait(2000); ok(e.asleep() and not e.display_on() and 86000 < e.alarm() <= 86400, 'Ctrl+On: the processor stops, with an alarm a day ahead')
    e.wait(10 * 3600 * 1000); e.key('on'); e.wait(2500); ok(not e.asleep() and e.display_on() and e.move_to(200, 100), 'ten hours later On wakes it')
    e.switch_off(); e.wait(5000); e.cmd('cable computer'); e.wait(3000); a = e.asleep(), 'step 5' in e.cmd('cable'); e.cmd('cable out'); e.wait(1000); ok(a == (False, True) and not e.notes, "a computer's cable wakes it too, and it answers")
with Emu() as e:                                                # TI-OS opens an example document: a snapshot while it reads from the flash chip
    for k, ms in (('', 1000), ('on', 1500), ('2', 1500), ('e', 700), ('right', 900), ('down', 500)): e.cmd(f'key {k}' if k else 'unplug', f'wait {ms}')
    e.cmd('key enter 60')
    for _ in range(30):
        r = e.cmd('flash', f'snap {d}/m.snap')
        if 'ready, 0 bytes' not in r: break
        e.wait(10)
    e.wait(50); there = e.mem(0x10000000, 0x4000000)
with Emu(d + '/m.snap') as e: e.wait(40); again = e.mem(0x10000000, 0x4000000)          # (the first command runs 10 ms after loading)
ok('ready, 0 bytes' not in r and sum(a != b for a, b in zip(memoryview(there).cast('Q'), memoryview(again).cast('Q'))) < 8, 'a snapshot in the middle of reading goes on exactly like the run it is from')
with Emu(real=True, park=1) as e:
    e.wait(1000); [(e.key(k), e.wait(400)) for k in ('2', 'down', 'right', 'on', 'a', '1', 'enter')]
    now = e.now(); there = e.mem(0x10000000, 0x4000000); began, _ = e.back(2000, [f'at {int(now)} dump 10000000 4000000 {d}/then'])
ok(began and began <= now - 2000 and open(d + '/then', 'rb').read() == there, 'it goes back two seconds and does exactly the same once more')
with Emu(log=os.path.join(d, 'cpu')) as e:                      # 900 blocks of random instructions, interpreted and translated
    e.wait(500); e.put(os.path.join(here, 'cputest.tns'), '/ndless/cputest.tns'); e.wait(1500); e.key('enter'); said = ''
    for _ in range(40):
        e.wait(500); said = ' '.join(e.mem(int(a, 16), 160).split(b'\0')[0].decode('latin1') for a in re.findall(r'\b1[0-3][0-9a-f]{6}\b', e.cmd('find cputest: done, 7')))
        if said: break
ok('cputest: done, 7200 runs of 900 blocks, 0 differ' in said and 'hash 3293f2d8' in said and not e.notes, 'translated code computes what the interpreter does')
with Emu(park=5, real=True, log=os.path.join(d, 'crash')) as e:     # crashtest.c: a write past an array's end, and 12000 instructions later the crash
    e.wait(1000); e.put(os.path.join(here, 'crashtest.tns'), '/ndless/crashtest.tns'); e.wait(1500); was = e.cmd('key enter', 'wait 3000'); pick = lambda s: re.findall(r'\[CRASH 1 .*?\n.*?\n.*?\n', s, re.S)
    ok('address 70000080' in e.notes[0] and 'r3=70000080' in e.way_in and '1999 times the same 6' in e.way_in and 'str\tr2,[r3 + 020]' in e.way_in, 'a crash: the instructions that led there, with the mistake')
    at = float(re.search(r'CRASH 1 ([\d.]+)', was)[1]); r = e.back(e.now() - at + 1000, [f'at {int(at - 900)} insns 1000'])[1]; ok(pick(was) and pick(was) == pick(r), 'and writing them down changes nothing')
with Emu(mhz=150) as e: e.wait(100); e.snap(d + '/slow.snap')
with Emu(d + '/slow.snap', real=True) as e:                     # whatever the snapshot's clock was
    e.key('2'); e.cmd('cpu'); e.wait(1000); c = {k: int(v) for k, v in re.findall(r'(\w+) (\d+)', e.cmd('cpu').split('since last:')[1])}
ok(abs(c['cycles'] + c['stall'] + c['idle'] - 396e6) < 1e6 and c['ifill'] > 1000 and c['dfill'] > 1000 and c['cycles'] > c['insns'], "at a real calculator's speed: 396 MHz, with its caches")
from newcalc import new_calculator
why = new_calculator(d + '/syn.snap', synaptics=True); ok(why is None, 'a new calculator with the older touchpad boots and takes Ndless' + (f': {why}' if why else ''))
if not why:
    with Emu(d + '/syn.snap') as e: ok(e.move_to(200, 100), "and a finger moves its pointer")
print('all good' if not bad else f'{bad} FAILED; log and files in {d}'); raise SystemExit(bool(bad))
