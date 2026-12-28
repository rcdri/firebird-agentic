# Firebird, driven by programs

A command line front end for Firebird (`headless/fbctl.cpp`) and a Python module (`emu.py`) that
presses keys, moves a finger over the touchpad, copies files, takes pictures and looks inside the
calculator. It is made for testing [Ndless](https://github.com/ndless-nspire/Ndless) programs from
scripts, without a window and without a calculator at hand.

```python
from emu import *
with Emu(real=True) as e:                       # as fast as a real CX II-T
    e.put('hello.tns', '/ndless/hello.tns')     # the calculator shows "Document Received"
    e.wait(1500); e.key('enter'); e.wait(2000)
    e.shot('hello.png')
    print(e.notes)                              # crashes, restarts, cache mistakes: should be empty
```

Emulated time only passes inside `wait`, `key`, `put`..., so a run repeats exactly.

## What it adds to Firebird

* **The speed of a real CX II-T** (`real=True`): processor cycles, caches, memory and flash chip, measured on one.
* **Programs that read the flash chip themselves**, past TI-OS (nMedia does): the controller's status bits, the chip's ID, and DMA channels 1 to 3.
* **Cache mistakes are reported**: code that runs on the emulator but would crash a calculator, because it
  was written to memory and the caches were not cleaned.
* **Crash notes**: what crashed, where, in which task, with the registers.
* **Devices on the port**: USB-C EarPods and other audio devices, whose sound can be saved, a charger, and a
  computer that uses the calculator as a USB drive or over MTP (`mtp.py`).
* **Both touchpads** of the CX II, with fingers that move at a given pace.
* **Sleep and battery**, the clock included.
* **Going back**: with `Emu(park=5)` copies of the running emulator are kept, so that the seconds before a crash can be run again.
  After a crash it does that by itself and writes down the last 100000 instructions that led there (`e.way_in`, `e.way_in_file`).
* **A look inside**: tasks, heap, tracepoints, watched memory, a profiler.
* Fixes in the core: more instructions translated on x86_64, pre-indexed loads and stores, GPIO ports 4 and up.

[COMMANDS.md](COMMANDS.md) lists every command, [TI-OS-6.4.0.74.md](TI-OS-6.4.0.74.md) what is known about the OS.

## Limits

* Linux. `real=True` needs x86_64, or `--nojit`.
* What looks inside TI-OS (tasks, heap, the pointer, `newcalc.py`) knows the addresses of one version:
  **CX II-T, OS 6.4.0.74**. Keys, files, pictures and devices do not depend on it.

## Setup

```sh
sudo apt install build-essential zlib1g-dev python3-pil git
git submodule update --init
make -C headless -j$(nproc) fbctl
```

**TI's software is not included**, nor is Ndless. These go into this folder (git ignores them):

| File | What it is |
|---|---|
| `calc/boot1.img` | boot1 of your own calculator |
| `calc/flash.img` | its flash image with the OS, as Firebird uses it. Make it with Firebird's window, or with `fbctl --create-flash calc/flash.img --manuf F --boot2 F --diags F --installer F` and then `sendos` |
| `ndless_resources.tns`, `ndless_installer_4.5.5-6.2.0-6.4.0.tns` | from an [Ndless](https://github.com/ndless-nspire/Ndless/releases) release for 6.4.0 |

Then, in this folder:

```sh
python3 newcalc.py calc/ndless_inst.snap     # a new calculator with Ndless on it, as a snapshot: what Emu() starts from
python3 selftest.py                          # half a minute: does everything work?
```

`cachetest`, `cputest` and `crashtest` are the self-test's programs for the calculator. `run_emu.sh` runs a file of commands without Python.
