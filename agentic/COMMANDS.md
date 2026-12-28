# fbctl commands

One per line, in a file (`--cmds FILE`) or on standard input (`--cmds -`, what `emu.py`
does). Times are emulated milliseconds, addresses hexadecimal. `"double quotes"` keep a
path with spaces together. Replies stand in `[brackets]`.

Options: `--snapshot F`, or `--boot1 F --flash F` for a cold boot; `--real` as fast as a real calculator (396 MHz, `cpu 1` and
`flash 70 4500 4000 40`, see State); `--mhz N` another clock; `--synaptics`, with a cold boot,
the touchpad of CX IIs before hardware revision AK (snapshots remember it; `newcalc.py` makes such a calculator); `--display ID`,
with a cold boot, another display (three bytes; the start: `ff05ff`, an "LXD IPS"); `--quiet` no debug output of TI-OS; `--nojit` the
interpreter only; `--park MS,KEEP,PREFIX`: going back, see below.

## Time, keys, screen
| Command | What it does |
|---|---|
| `wait MS` | let the calculator run. While it is asleep only its clock does: a day takes a second |
| `now` | emulated time in us |
| `key NAME [MS]` | press a key (120 ms); names as on the calculator: `enter ret esc tab menu ctrl shift doc del var on equ plus minus mult div pow neg comma dot space pi trig cat flag 0`..`9 a`..`z`, `click` (middle of the pad), `up down left right upleft`... (its edges; as with a finger the button goes first and the pad is free 20 ms later) |
| `hold NAME`, `release NAME` | for chords: `hold ctrl`, `wait 200`, `key menu`, `wait 200`, `release ctrl` |
| `shot FILE.ppm` | the screen, with TI-OS's pointer |
| `echo TEXT`, `quiet 0\|1`, `quit` | |

## A finger on the touchpad
Coordinates 0..2327 and 0..1690, y grows towards the top edge.

| Command | What it does |
|---|---|
| `pq US X Y C D` | queue one report of the pad, US microseconds after the start: C touched, D pressed |
| `pstart` / `tpclear` | send the queue at those times, whatever else runs / drop the counts (a new `pq` drops the rest) |
| `glide X Y`, `press`, `unpress`, `lift` | the same by hand |
| `i2cns NS` | time a byte takes on the pad's bus (22500 is about real; 0 = instantly) |

## Files (TI's own USB link)
| Command | What it does |
|---|---|
| `put LOCAL REMOTE` | REMOTE with the file name. Then "Document Received" is up with *Open* selected: `key enter` |
| `get REMOTE LOCAL`, `ls DIR`, `mkdir DIR`, `rm FILE`, `rmdir DIR`, `sendos FILE` | a file that does not exist takes `get` 30 s to give up |
| `async 0\|1`, `busy` | `async 1`: the commands that follow do not wait for a running transfer (also not `msc`'s), so the calculator can be used during one; `busy` tells whether one is; `async 0` waits again. From Python `e.meanwhile(True)`, `e.busy()` |
| `unplug` | the computer's cable comes out (`put`, `ls`... plug it in by themselves) |
| `usbon`, `usboff` | connect or drop only the link |

## Something in the top port
| Command | What it does |
|---|---|
| `plug audio` | USB-C EarPods behind a passive adapter: a USB Audio Class 2 device that answers when a program takes the host role and switches its 5 V on |
| `device NAME [SEED]` | what `plug audio` plugs in from now on. `earpods` (as at the start; `earpods 1`: they do not answer GET_INTERFACE), `dongle` a USB-C headphone adapter (UAC 2, with a microphone), `hidac` a high-speed converter, `headset`, `fixed`, `range`, `mono` older ones (UAC 1), `stick`, `keyboard`, `hub`, `phone` without sound, `mute` one that never answers, `endless` one with 65535 bytes of configuration, `odd SEED` one of them damaged: its descriptors, and how it answers |
| `hub PORT [full]`, `hub out`, `hub in`, `hub 0` | what `plug audio` plugs in is a four-port USB hub with the device at PORT and a keyboard at another; `full`: a full-speed hub. Through a high-speed one, full-speed devices need split transactions, and get siTDs. `out`, `in`: the device is pulled out of the hub and put back. `0`: no hub |
| `plug none` | it comes out |
| `portoff` | back to Firebird's own port model (needed for `put`, `ls`, `msc` and `cable` after `plug`). While a program still is the host there, or its 5 V have not gone, a computer finds nothing: that takes until the program lets go |
| `audio stat` | packets, gaps, ms lost, starts, stops, rate |
| `audio file F` / `audio close` | record what they hear (16-bit stereo) |
| `audio clear` | counters to 0 |
| `otg` | the port's registers |
| `cable computer\|charger\|out` | a cable with 5 V: a computer without TI's software, which only gives an address; a charger; nothing. When what happens is from a real calculator's log: 5 V, suspend after 100 ms, resets after 170 and 250, the address after 330; 5 V gone 210 ms after it comes out, the session over after 430. A program that refuses the computer's request is asked again after a reset, three times in all. `put`, `ls` and `msc` plug in a computer by themselves |
| `cable suspend\|resume\|reset`, `cable` | that computer goes to sleep, wakes, resets the bus; how things stand |
| `msc attach3`, `msc in F`, `msc out F`, `msc unplug`, `msc off` | a computer on a program's own USB interface: raw bulk transfers (`mtp.py` speaks MTP over them) |
| `msc attach2`, `msc tur`, `msc readmap MAP IMG`, `msc writemap MAP IMG`... | the same for USB mass storage: MAP has lines "sector count", IMG is the disk image (see core/usbmsc_host.cpp) |
| `msc ctrl TYPE REQUEST VALUE INDEX LENGTH` | any request on the control pipe, all in hex: `msc ctrl 80 6 100 0 12` asks for the device descriptor. The answer: `[ctrl st=0 len=18 1201...]`; st=1: refused, st=2: none within 2 s |
| `msc cancel` | somebody cancels the copy on the computer: it sends and reads no more (Windows and libmtp then send `msc ctrl 21 64 0 1 6`) |
| `msc pause MS` | the computer neither sends nor reads for so long, and goes on then. The calculator can put two packets into its FIFO meanwhile, no more |
| `msc portreset`, `msc unplug` ... `msc replug2` | the computer resets the port and finds the calculator anew; the same with the cable out and in (after either `mtp`: no SCSI commands) |
| `msc silence` | the longest time in ms for which the calculator has kept that computer waiting, since the last look. It gives up after 30 s in which nothing moves |

If TI-OS's charger comes on while a program powers the port, the port goes over-current after
60 ms, as on the calculator.

## Battery, sleep, clock
| Command | What it does |
|---|---|
| `power` | awake or asleep (the processor stopped, the memory kept), what may wake it, the clock's next alarm, when it last fell asleep and how long the flash chip had been idle then |
| `battery [MV]` | the battery's voltage, 4100 at the start. TI-OS shows 100, 75, 50, 25, 10, 2, 0 %, warns, and switches off after a minute below 3400 |
| `rtc 0\|1` | the calculator's clock stands still, or runs (as at the start: from 2026-12-22 12:00, with emulated time) |
| `rtc set +S`, `rtc set -S` | somebody sets it S seconds forwards or back |

The On key, the clock's alarm and a cable with 5 V wake it, as far as TI-OS allows them. From Python: `e.switch_off()`, `e.asleep()`, `e.alarm()`.

## Going back
With `--park 5000,4,/tmp/p` (`Emu(park=5)`) the emulator puts a complete copy of itself aside every 5 s of emulated time, the last four of
them, and prints `[park MS line N pid P]`: when, and how many commands it had had. That costs 3 % and changes nothing. To go back to one write a line `OUT EXTRA CMDS` into the
pipe `/tmp/p.MS`: files for its output, for commands to run at once (traces; `at MS ...`) and for those that follow: the ones that were
given from line N on, and `quit`. It does exactly what was done then, to the last bit of memory; this one stays where it is, and the copy can be asked again. In Python
`e.back(2000, ['tp 1042c694 receive', ...])` does all that. After the first crash or restart it goes back by itself and keeps the last 100000
instructions before it (`insns`, below): `e.way_in` is the end of them, `e.way_in_file` all, `explain(e.way_in, syms)` puts function names in,
`Emu(park=5, insns=N)` changes how many (0: none) and `e.before_crash(MS, N, FILE)` does it for another crash. Traces that are set there are not removed by the commands of that time. Files
that commands read (`msc out F`, `put F`) must still be there as they were: `Mtp` keeps its own for that, others can be given to `e.spend(F)`.

## Looking inside
| Command | What it does |
|---|---|
| `peek ADDR N`, `poke ADDR VALUE`, `dump ADDR LEN FILE` | memory (`mmio`, `lcdreg OFF N`, `lcdset` for registers) |
| `find TEXT` (without quotes; the first 8), `findw WORD`, `pte ADDR` | where a text or a word is; how the OS maps an address |
| `tasks [NAME]` | every task of TI-OS: state, least free stack ever, calls it waits in |
| `tp ADDR NAME [WORDS\|bt [MEM]]` | print registers and task whenever ADDR runs, with the words r0 (or MEM) points to, or the calls that led there |
| `tpq ADDR NAME`, `tpstat`, `tpclear`, `tpoff [ADDR]` | only count, and the longest time between two hits |
| `watchw ADDR [WORDS]`, `unwatch` | print who writes there |
| `who [0]` | how much of the processor each of TI-OS's tasks has had since the last `who` ("nobody": it waited; interrupts count for the task they stop); `who 0` prints it and ends the counting |
| `insns N [FILE [quit]]` | keep the last N instructions (76 bytes each) until the first crash or restart; then the end of them is printed, with loops told once, and all go to FILE: address, code, the registers it changed, tasks and interrupts. `quit`: that is the end of the run. `insns now` writes them at once, `insns 0` stops. Runs slower meanwhile, but exactly as without |
| `iotrace BASE MASK [N [PCBASE PCMASK]]` | the next N accesses to I/O registers |
| `cache stat`, `cache 0\|1` | the check for missing cache maintenance (below), on by default |
| `prof MS [FILE]` | program counter samples |
| `usbtrace 1`, `usbregs`, `i2clog 1`, `regs`, `crashes` | |

## State
| Command | What it does |
|---|---|
| `snap FILE` | save everything, also what is in the port (FILE.bench); start from it with `--snapshot FILE`. That run goes on exactly like this one, its first command 10 ms later |
| `at MS COMMAND` | COMMAND when the calculator's clock (`now`, in ms) stands there, in the middle of a `wait` too; one that takes no time itself |
| `mhz N` | the processor's clock |
| `cpu [0\|1 [I D FILL SINGLE WRITE BACK SRAM IO]]` | `cpu 1`: the ARM926EJ-S's own cycles for every instruction, with I and D KB of cache (16 8), and in cycles: a cache line from memory (85), a single word past the cache (50), a word written (6), a line written back (24), a word of SRAM (20) and of I/O (30). `cpu 0`, the start: one cycle an instruction. Alone: what was counted since the last time, also how many pictures the DMA has copied to the display, and how many of them had old pieces, because the new ones were still in the data cache: the display then shows them, as the real one does |
| `flash [READ WRITE ERASE [BYTE]]` | what the flash chip takes: µs to read a page, write one, erase a block, ns for a byte on its bus. At the start 70 300 2000 40, the data sheet's typical values; `flash 0`: done at once; alone: how things stand, and the pages read, written and erased since the last time |
| `saveflash FILE` | a copy of what the flash chip holds now. A restart of this calculator: start from it with `--boot1 calc/boot1.img --flash FILE`, from Python `Emu(None, args=['--flash', FILE])`. Ndless has to be installed again then, or comes by itself 25 s later with its persistent loader (`persistent_6.2.0-6.4.0.tns` copied to `/ndless/persistent.tns` and opened once before). FILE must stay: snapshots of such a run hold only what has changed since |

## What it reports by itself
* `[CRASH ...]`: every CPU exception with registers, task and stack. `[RESET ...]`: the calculator restarts.
* `[CACHE ...]`: a mistake that works here and fails on the calculator, once per place. Firebird
  has no caches; this keeps track of what the real ones may hold (32-byte lines, write-back) for
  the memory the USB controller uses and for code that was changed: the controller reads
  something not cleaned, the processor reads its old copy of something the controller wrote, code
  runs that was changed without cleaning and flushing. A place is checked from its second use on.
  (What the DMA copies to the display is not reported here: with `cpu 1` look at the count of `cpu`, it has to stay 0.)
* `[usb stuck ...]`: nothing has moved for 30 s in a file transfer, with the last packets both ways. `[usb link: no answer ...]`: a
  packet got lost in TI-OS and is sent again, as TI's software does.
* `[bench ...]`: what happens at the port (5 V, role changes, audio gaps, charger, a computer's request refused), and what wakes the calculator.
* `[SLEEP ...]`: the processor stops while the flash chip is still writing.
* `[usb file changed ...]`: a file that `put` was sending has become shorter meanwhile; the calculator got zeros for the rest. Two tests that
  run at the same time must not write the same file.
* `[msc timeout ...]`: that computer has given up. Pulling the cable (`unplug`, `cable out`, `usboff`) makes whatever is running fail at once.
* `[EMULATOR ERROR ...]`: Firebird itself gave up. `[stuck ...]`: emulated time stands still.
