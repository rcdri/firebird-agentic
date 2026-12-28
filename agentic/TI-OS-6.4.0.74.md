# TI-OS 6.4.0.74 on the CX II-T, from the inside

Found by reading and tracing it in the emulator, for programs that stay resident or run over
a live TI-OS. Addresses are for exactly this build: compare a few instructions before relying
on one.

## Tasks and events
* Nucleus. The GUI is task `gui`, priority 50 (lower runs first), 64 KB of stack; the touchpad,
  keypad, USB and storage tasks are above it. The tick is 336 cycles of 32768 Hz: 10.254 ms;
  TI-OS counts them at 0x1147c234 (its loader at 0x132c8b84), and its log files give times in them.
* `get_event` 0x102ffea8 waits for ever if nothing comes. Send 0x1042c96c / 0x1042c920, receive
  0x1042c694(wait, ev), pack 0x1042c130, unpack 0x1042c190. An event's low byte: 1 move, 2 press
  at the pointer, 4 release, 8 key down, 0x10 key up, 0x20 command (id in the low half of word 5).
  Word 0 is the time in ticks.
* Commands that come by themselves: 0x1b71 every 1.025 s, 0x1b72 cursor blink, 0x1b9a file
  received, 0x1b98 standby (upper half: 0x81/0x82 get ready to sleep, 0x20 and 0x220 awake again).
* With every event `get_event` starts a timer of 1000 ms (0x10c53d84; started by 0x1002022c). If the program does
  not ask for the next event in time, the clock takes the pointer's place (shape 7 in 0x1148d1fc). The next `get_event`
  first ends that (0x10020134): the old shape, a mouse move, and a 0x1b71 straight to the front window. The file
  browser then reads its folders again (0.3 s, with the storage busy) and paints, also over a program that has the
  screen. A resident program that reads the events itself should call 0x10020134 after them. Its record at 0x113c4a90:
  +8 whether the pointer was awake before (0x1140a698 is 0 under the clock), +12 the clock is up.
* 0x113c66d0 counts what is open on top of the view: a menu, a dialog, a list in one (0x1004c4ec: is there any?; 0x1004c564 and 0x1004c61c count).
  (Not counted: the boxes of 0x1004165c, "Low Memory" for one. They belong to no window, and nothing breaks when others come and go meanwhile.)
  While it is not 0 no event hook may refresh TI-OS's views, or open a box of its own: that takes the windows away from under them, and TI-OS
  crashes when they are closed. Menus run in the main event loop; every dialog, and every list in one, has a loop of its own, deeper on the stack.
* 0x113c66cc points to the GUI's state: + 0x66c an app's menu that is open, + 0x6ac another popup, + 0x6e4 what is shown: there + 0x1c the view (a
  byte: 0 home, 1 document, 2 Scratchpad, 3 page sorter, 4 file browser), + 0x10 the browser.
* 0x10039c70(what, 1, path, 0, 0, 0) is how TI's link tells the GUI what a computer has done: 2 a document received, 4 one deleted (both with a
  box), 6 a folder created, 7 one removed (without); PATH is UTF-8 and begins in My Documents. It sends 0x1b9a: TI-OS closes a menu that is open,
  changes that one entry if the browser is shown, and opens the box from its own loop, over any view. The sender waits while the event queue is
  full, so in the GUI's task look first: queue 0x1140a818, + 0x28 the words that are free, 7 for each event, room for 500.
* Ndless's `refresh_homescr` (0x10336548) goes to the home screen and `refresh_docbrowser(0x1b5a)` (0x1033729c) to the browser. Only one after the
  other makes the browser read its folders again. From any other view they take the user away.
* While a hook keeps the event task the commands wait: a "get ready to sleep" can arrive when the calculator has slept and is awake again.
* Keys: the pad's edges are 0x07 left, 0x17 up, 0x27 right, 0x37 down and repeat after 710 ms, then
  every 154 ms, as an up and a down with the same time. Keypad keys do not repeat. Pressing the
  middle while the pointer is hidden: 0xFB or 0x01. On 0xFD, Ctrl+On 0xF0, "?!" 0x79. u, v and w have
  other codes in upper case; 4 and pi share 0x72: look at the character too.
* In the file browser a letter selects the next entry that begins with it, but only among those on the same level:
  with "My Documents" selected letters do nothing.
* The display timer (slot 0x113c1b70, about 10 a second) and the one-second timer run on the stack of
  the timer HISR `SYSTEM H`: **1 KB in all** (0xa40021fc..0xa40025f0), some 900 bytes left on entry.
  No printf there.

## Pointer
* A hardware cursor, moved by the touch driver's interrupts whatever the GUI does. Its tip:
  `*(0x113c3868 + 0x180)` + 12 / + 16. Awake: 0x1140a698. The pad's last report is at 0x1144dcb8: + 4 a finger is
  down, + 0x528 x and y (16 bits each), + 0x52c the pressure (a byte), + 0x534 pressed, + 0x110 how many there were (now
  and then one counts twice). TI-OS takes every change of the pad's button for a finger: if button and finger go in the
  same report, + 4 stays 1 until the next finger has come and gone. The pressure is 0 then, and never under a finger.
  Hide: 0x103ce078.
* The tip stops at (1, 2) and (318, 238), in every app.
* It hides 6.2 s after the last touch (Geometry, Data & Statistics and Vernier never hide it), and with every
  key. It comes back only for a quick stroke, which does not move it: more than 4 reports, more
  than 2 of them over 8 steps.
* Two touchpads with a driver each: CapTIvate from hardware revision AK on (a step is 2 units),
  Synaptics before (it counts itself, about 4 units a step). 0x11439cb0 points to the driver's speed
  table, 0x10c4e2e8 or 0x10c4e4c0. To wake the pointer the first wants strokes of 1000 to 2000
  units a second, the second 1500 to 3500, depending on the time between reports.
* With a menu open that a key opened there is no pointer: strokes move the selection.
* Under a resting finger, which always trembles a little, it creeps down and to the left, about
  5 pixels a second: small steps are rounded that way.

## USB port
* The controller is a Faraday FOTG210. With nothing plugged in the driver looks at the port every
  366 ms (second timer of the 0x900C0000 block: load 0x900C0020, control 0x900C0028) and every
  fourth time switches the controller off for 75 ms (PMU 0x90140008, bits 0xC00).
* If it finds a program's own 5 V there it takes that for a computer, sets the controller up as a
  device and 5 s later turns the charger on: over-current. Stop those looks during a host session.
* A computer's cable, in the driver's words in the log: DEVICE_ENABLE with the 5 V, SUSPEND after 100 ms, CONNECT, RESUME and
  RESUME_COMPLETED with the first bus reset after 170, CONNECT again after 250, CONFIGURED after 330. If no data comes for 5 s
  it calls that "USB WALL", a charger. A computer without TI's software gives "write failed(0!=77)" every 15 s, harmless.
  Out: SUSPEND at once, UNCONFIGURED and DISABLE after 210 ms.

## Standby
* The display dims after 90 s without a key, and standby comes after the time at 0x113ea3ac (18000, in 1/100 s). What runs then:
  0x10102168. Ctrl+On goes nearly the same way. In the 0.7 s that TI-OS then takes to go to sleep it does not hear the On key.
* With a power provider on (0x113ec8dc: 0 CTB, 1 USB, 2 charger; set by 0x101052a8(provider, on))
  only the display goes off and everything else runs on; the pad still moves the pointer (type 1 events come),
  presses and keys are not handed out.
* Without one, deep sleep: about a second after Ctrl+On the USB controller and the touchpad are off and the processor stops, with all
  tasks frozen where they are. TI-OS has written its own log then and leaves the flash chip alone for the last 450 ms. The On key, a cable
  with 5 V and the clock's alarm wake it (what may do so is in 0x90140004, what did in 0x90140000): the boot ROM runs, and TI-OS goes on.
* TI-OS sets alarms with 0x10101824(which, seconds, ...): 1 "Save Document", 600 s after it has gone to sleep by itself (not
  after Ctrl+On), when a document is open; 4 "Battery Check", every day; 2 "Hibernate", after two days. For the first two it is awake
  for 2.5 and 1.5 s with the light off, and programs run on for that time. After the last one the calculator is off altogether: On
  is a cold start, without Ndless. So a resident program should have saved everything before it lets TI-OS sleep.
* Some 0.15 to 0.3 s after Ctrl+On TI-OS stops looking at the keys, and when it wakes up it does not look which are down. A Ctrl let go
  later than that still counts as held, and the next press of Ctrl is ignored (once; the other keys are not affected).

## Battery
* 0x113ec568: seconds for which the voltage has been too low; + 0x10 what the calculator runs on in mV, + 0x18 its step; + 0x28 and + 0x30 the
  same for the battery (0 to 6: 100, 75, 50, 25, 10, 2, 0 %).
* After 60 s at 3399 mV or less TI-OS switches off altogether, whatever power provider is on; the next start is a cold one.

* TI-OS answers what a computer asks on the control pipe also for interfaces that a program has added to its descriptors: status, "clear halt".
  It refuses class requests: an MTP device's cancel (0x64), reset and status, a drive's reset and "max LUN". A program can see them go by
  where TI-OS reads the request (0xB00001D0, twice).

## Memory and storage
* The heap: pool pointer at 0x113260e8, free bytes at +0x2C, about 28 MB on a fresh start. When it
  runs out TI-OS puts its own screen back over yours. malloc and free may be used from any task.
  The pool: +0x0C a lock, +0x2C free bytes, +0x34 the first free block. A block: +0 the next one, +4 the one before, +8 is it free, +0x0C the
  pool, +0x10 and +0x14 the next and the previous free one; 16 bytes in front of what malloc (0x10420840) returns. NULL when there is none.
* Below about 1 MB TI-OS shows "Low Memory" (Enter closes it when its OK is selected). With less than about 200 KB the Scratchpad restarts the
  calculator when it opens, and with nothing at all TI-OS crashes in its own boxes. So a resident program leaves it a megabyte.
* A file that a program has open cannot be deleted in the file browser: it asks twice, and then nothing happens. The folder it is in can be
  renamed and moved; the program reads on, but does not find the file under its old path any more. Cut takes the rest of the folder and leaves that file.
* Cut in the file browser reads the files into memory (twice their size) and deletes them at once. They are in the clipboard only (*0x11414564: + 4 how
  many entries, + 20 the entries: contents, size, kind, "docbrowser/..." for files) until they are pasted, and leaving the browser empties it: then they are gone. Pasting does not empty it.
* The browser's object is at word 4 of the view, that at word 441 of the application (*0x113c66cc); + 892 in it is 1 while a name is typed in the list
  (Rename, New Folder). When that ends TI-OS moves the folder in an event loop of its own and goes on with the same object: a program that opens the home screen and
  the browser again from an event hook just then (`refresh_homescr`, `refresh_docbrowser`) crashes it. The main loop always asks for events from the
  same depth of the stack, all others at least 1 KB further down: that tells them apart.
* The browser puts up with entries whose file has gone meanwhile: opening, renaming, copying or deleting them does nothing bad.
* When a computer fetches a file over TI's link, the link's task sends the event task a message (type 0x20, 0x1b9a; what it points to begins with 1, and + 0x410 is where the
  answer goes) and waits for the answer without end: a program that keeps TI-OS from its events for long keeps the computer waiting. Sending, deleting and listing need no answer.
* Address 0 is ordinary writable memory with the exception vectors: a write through a null pointer
  goes unnoticed until the next interrupt.
* Opening or `stat`ing a path that is not cached takes 0.1 to 1 s of processor time; reads block the
  task for as long as the NAND takes.
* `stat` looks for the file in its folder from the beginning: for all files of a folder of 300 that takes 5 s. But what `opendir` returns begins
  with Nucleus's DSTAT of the entry that the next `readdir` returns: + 0x0d the name, + 0x10d attributes (0x10 a folder), + 0x118 time and
  + 0x11a date of the last change as FAT has them, + 0x120 the size. Copy it before each `readdir`: the same folder takes 0.4 s then.
* `stat`'s times are seconds from 1980 on, not 1970, with the seconds of a minute halved, and a day less after February in leap years.
* How much is free takes less than 10 ms: word 23 of the file system's driver table (disk, &sectors per cluster, &bytes per sector, &free
  clusters, &clusters). When nothing is free `fopen(..., "wb")` fails for a new file; an old one can be written again if it does not grow.
* Reading goes at 4 MB/s in pieces of 4 KB and at 8 MB/s from 64 KB on (newlib's `fread` takes 1 KB at a time: `read` large pieces
  directly). TI-OS switches the MMU off and empties the caches for every page. Going to another part of the
  storage costs a step of 0.1 s: the flash layer reads about 1000 pages of its own. Opening a file takes one to five
  such steps, a jump in a large file up to two. Writing a small file takes 0.2 s or more. The storage is locked
  meanwhile, for all tasks. When two tasks read in turns each turn costs such a step: read 64 KB or more per turn.
* Memory at 0x10000000 is write-back cached; the display (0xA8000000) and SRAM (0xA4000000)
  write-through.
* TI-OS paints into a picture of its own in memory (320 x 240, RGB565, at word 1 of the structure 0x113c1b44 points to; it does not begin at
  a cache line). The display's interrupt copies it with DMA channel 0 (0xBC000000), at the next frame after 0x10006de4 was called; a timer,
  DISPCPY, does that ten times a second. The DMA reads the memory, and **nobody cleans the data cache for it**. TI-OS gets away with
  that because it only writes there, and the processor brings nothing into the cache for a write. A program that *reads* this picture
  (to put it back later, or to blend something in) does, and then what it or TI-OS writes there stays in the cache for a while: pieces of
  16 pixels are old on the display, now here, now there. So clean and invalidate those lines (c7,c14,1) after every access, reading too.

## Logs
* TI-OS writes logs of its start, restarts and hardware. `get /NspireLogs.zip FILE` fetches them over TI's link, packed on the fly
  (the folder listing shows the file with size 0). On a calculator TI's own software saves the same file: comparing the
  two is how `--real` was set; the hardware revision, touchpad and display drivers are in there too.

## Ndless r2023
* Its system call handler keeps the return state in two global words: calls from two tasks at once
  collide. Resident code in another task should call TI-OS directly.
* A program runs with interrupts off from beginning to end: TI-OS and every resident program stand still meanwhile, and so do their timers'
  interrupts. A program may leave the timer block at 0x900C0000 (nSDL uses it, and so may you) stopped or at another speed: look at it afterwards.
  `msleep` borrows TI-OS's tick timer (0x900D0000) and masks the interrupt controller; with interrupts switched on it never returns.
* The program loader runs with interrupts off: 0.3 s for a 700 KB program at 150 MHz, plus the time
  the key stays down.
* Returning from main() sets newlib's `_impure_ptr` to NULL: a resident program leaves with `_exit()`.
* `clear_cache()` cleans the data cache and then throws both caches away. For one changed place,
  clean its line (c7,c10,1), drain (c7,c10,4) and flush the instruction line (c7,c5,1) instead.
