# fluxBox

A low-level emulator of the 1981 IBM PC (5150), the 1983 IBM PC/XT (5160) and a generic XT clone, written in C++ with Qt 6.

fluxBox emulates the chips and runs a real BIOS on them, either IBM's or the open-source
[GLaBIOS](https://glabios.org); no BIOS call is intercepted or replaced.

| Part | Emulation |
| --- | --- |
| CPU | Intel 8088 at 4.77 MHz, with undocumented opcodes and a prefetch queue timing model |
| System board | 8259 interrupt controller, 8253 timer, 8237 DMA, 8255 ports, DIP switches, PC speaker |
| Display | MDA or CGA, both driven by a 6845 stepped one character at a time |
| Floppy | NEC 765 adapter, up to two drives, 160K to 720K `.img` files |
| Hard disk | IBM (Xebec) Fixed Disk Adapter, up to two `.img` disks of up to 136 MB |
| Memory | 16 to 640 KB on the PC, 64 to 640 KB on the PC/XT |

Not emulated: the 8087, serial ports, joysticks, cassette storage, CGA snow and CGA composite colour.

## ROM images

IBM's ROMs are copyrighted and not included. Put your copies in a `roms` folder next to the program, or choose a
folder under **Configuration > Settings > ROMs**. An installed 86Box ROM set is found automatically. Files are
recognised by their contents, so names do not matter.

To start without IBM's ROMs, choose **GLaBIOS** under **Configuration > Settings > BIOS**. It comes with fluxBox and
boots from a disk. The **Generic XT clone** machine always uses it (or a custom BIOS), so it needs no IBM ROM to
start; it runs at 4.77 MHz, with no turbo mode. Cassette BASIC and hard disks still need IBM's BASIC and Fixed Disk Adapter ROMs.

| Needed for | ROMs |
| --- | --- |
| IBM PC | BIOS of 04/24/81, 10/19/81 or 10/27/82, and Cassette BASIC C1.00 or C1.10 |
| IBM PC/XT | BIOS of 11/08/82, 01/10/86 or 05/09/86 (two chips) |
| Hard disks | Fixed Disk Adapter BIOS 62X0822 |
| Correct font | Character ROM 5788005 |

GLaBIOS 0.8.0 is copyright 640KB and contributors, under the GNU GPL v3. Its licence, notices and source are in
[third_party/glabios](third_party/glabios), and in the `glabios` folder of every package.

## Using it

1. Open **Configuration > Settings** and choose the machine, memory, display and disks.
2. **Machine > Power On**. The power-on self test counts memory at the original speed, which takes about a minute with
   640 KB. **Machine > Speed** shortens the wait.
3. Save the machine with **Configuration > Save**. `fluxBox machine.fluxbox` opens and starts it directly.

Every key the original keyboard has goes to the emulated machine. The host keeps F11 (full screen), F12 (pause) and
Ctrl+F12 (send Ctrl+Alt+Del).

### Hard disks

Create an image with **Disks > New Hard Disk Image**, attach it under **Settings > Disks**, then run `FDISK` and
`FORMAT` in DOS. Images are plain sector dumps with 17 sectors per track.

- The 1981 PC BIOSes do not look for adapter ROMs. To use a hard disk in the PC, choose the 10/27/82 BIOS.
- The adapter's ROM knows four drive types: 306x4, 612x4, 615x4 and 306x8. For any other geometry fluxBox changes a
  drive table entry in its in-memory copy of the ROM.

### Configuration files

`.fluxbox` files are JSON. Paths inside the same folder are stored relative to the file, so a folder containing a
machine and its disks can be moved.

## Building

Requires CMake 3.21, a C++20 compiler and Qt 6.4 or later. Qt Multimedia is optional; without it there is no sound.

On Windows with [MSYS2](https://www.msys2.org), in the UCRT64 shell:

```sh
pacman -S --needed mingw-w64-ucrt-x86_64-{gcc,cmake,ninja,qt6-base,qt6-multimedia,nasm}
cmake -B build -G Ninja
cmake --build build
./build/fluxBox.exe
```

## Windows packages

```sh
cmake --build build --target portable    # build/fluxbox-v<version>-portable-win64.zip
cmake --build build --target installer   # build/fluxbox-v<version>-setup-win64.exe
```

Neither needs anything else on the machine that runs it. The installer target requires [NSIS](https://nsis.sourceforge.io);
run CMake again after installing it.

- **Portable zip:** unpack anywhere. Settings stay in the folder because of the `portable.txt` file there; keep ROMs,
  configurations and disk images inside it too.
- **Installer:** installs for the current user without administrator rights. Uninstalling leaves your ROMs, disks and
  configurations alone.

## Tests

```sh
ctest --test-dir build -j 8
```

The unit tests always run, as do the GLaBIOS floppy tests if NASM is installed. Two CMake options enable the rest:

- `-DFLUXBOX_ROM_DIR=<folder>` boots every BIOS revision through its self test into BASIC and exercises the floppy
  controller.
- `-DFLUXBOX_CPU_VECTORS=<file>` checks the CPU against results captured from a real 8088. Create the file from the
  [SingleStepTests/8088](https://github.com/SingleStepTests/8088) `v2` folder with `tests/convert_vectors.py`.

`fluxbox-headless` runs a scripted machine without a window; its options are listed at the top of
`tests/headless.cpp`.
