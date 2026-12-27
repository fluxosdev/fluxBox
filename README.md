# fluxBox

A low-level emulator of the 1981 IBM PC (5150), the 1983 IBM PC/XT (5160), the 1984 IBM PC/AT (5170) and generic XT
and 286 clones, written in C++ with Qt 6.

fluxBox emulates the chips and runs a real BIOS on them, either IBM's or an open-source one:
[GLaBIOS](https://glabios.org) for the PC and XT, [Atlas 286](https://barelybooting.com/atlas286/) for the 286
machines. No BIOS call is intercepted or replaced.

| Part | PC, PC/XT and XT clone | PC/AT and generic 286 |
| --- | --- | --- |
| CPU | Intel 8088 at 4.77 MHz, with undocumented opcodes and a prefetch queue timing model | Intel 80286 with real and protected mode, 6 or 8 MHz on the AT, 6 to 25 MHz on the generic 286 |
| Math coprocessor | Optional Intel 8087, with its interrupt wired to the NMI | Optional Intel 80287 at two thirds of the processor's clock, with IRQ 13 |
| System board | 8259 interrupt controller, 8253 timer, 8237 DMA, 8255 ports, DIP switches, PC speaker | Two 8259s, 8254 timer, two 8237s, 8042 keyboard controller, MC146818 clock and CMOS memory, PC speaker |
| Floppy | NEC 765 adapter, up to two drives, 160K to 720K `.img` files | The same with 360K, 1.2M, 720K and 1.44M drives |
| Hard disk | IBM (Xebec) Fixed Disk Adapter, up to two `.img` disks of up to 136 MB | AT fixed disk controller with IDE commands, up to two `.img` disks of up to 528 MB |
| Memory | 16 to 640 KB on the PC, 64 to 640 KB on the PC/XT | 256 KB to 8 MB |

Every machine can have:

| Part | Emulation |
| --- | --- |
| Display | MDA or CGA, both driven by a 6845 stepped one character at a time, or EGA with 256 KB on an Enhanced Color Display |
| Serial ports | COM1 and COM2 (8250), with a Microsoft serial mouse, a file that records the output, or nothing connected |

Not emulated: joysticks, cassette storage, CGA snow and CGA composite colour. Serial ports cannot be connected to the
host's ports or to a network.

## ROM images

IBM's ROMs are copyrighted and not included. Put your copies in a `roms` folder next to the program, or choose a
folder under **Configuration > Settings > ROMs**. An installed 86Box ROM set is found automatically. Files are
recognised by their contents, so names do not matter.

To start without IBM's ROMs, choose **GLaBIOS** or **Atlas 286** under **Configuration > Settings > BIOS**. Both
come with fluxBox and boot from a disk. The **Generic XT clone** and **Generic 286 PC** need no IBM ROM to
start. Some options still do: Cassette BASIC, a hard disk in a PC or XT, and the EGA, for which the package has no
open-source BIOS. The generic 286 can also run IBM's AT BIOSes.

| Needed for | ROMs |
| --- | --- |
| IBM PC | BIOS of 04/24/81, 10/19/81 or 10/27/82, and Cassette BASIC C1.00 or C1.10 |
| IBM PC/XT | BIOS of 11/08/82, 01/10/86 or 05/09/86 (two chips) |
| IBM PC/AT | BIOS of 01/10/84, 06/10/85 or 11/15/85 (two chips, U27 and U47) |
| Hard disks in the PC and XT | Fixed Disk Adapter BIOS 62X0822 |
| EGA | Enhanced Graphics Adapter BIOS 6277356 |
| Correct font on MDA and CGA | Character ROM 5788005 |

GLaBIOS 0.8.0 is copyright 640KB and contributors, under the GNU GPL v3. Its licence, notices and source are in
[third_party/glabios](third_party/glabios), and in the `glabios` folder of every package.
Atlas 286 0.91 is copyright Tony Atkins, under the MIT licence, in [third_party/atlas286](third_party/atlas286) and the
`atlas286` folder. It is a preview release.

## Using it

1. Open **Configuration > Settings** and choose the machine, memory, display, disks and serial ports.
2. **Machine > Power On**. The power-on self test counts memory at the original speed, which takes about a minute with
   640 KB. **Machine > Speed** shortens the wait.
3. Save the machine with **Configuration > Save**. `fluxBox machine.fluxbox` opens and starts it directly.

Every key the original keyboard has goes to the emulated machine. The host keeps F11 (full screen), F12 (pause),
Ctrl+F11 (release the mouse) and Ctrl+F12 (send Ctrl+Alt+Del).

### Mouse

Set a serial port to **Microsoft serial mouse** under **Settings > Ports** and load a mouse driver in DOS. Click in the
machine's picture to capture the mouse; Ctrl+F11 or the middle button releases it.

### Math coprocessor

Tick **Coprocessor** on the first page of the settings to fit an 8087, or an 80287 in the PC/AT and generic 286.
fluxBox sets the DIP switch or the CMOS memory to match. Only programs written for a coprocessor get faster.

It is calculated in software with the full 80-bit precision, and behaves like Intel's chips before the 387: for
example, it has no `FSIN`, and infinity has no sign until a program selects affine mode. Results are rounded correctly,
so the last digit of a logarithm or tangent can differ from the real chip's.

### PC/AT and generic 286

- fluxBox writes the drives, memory and display you chose into the CMOS memory at every power-on, and sets the clock
  from the host, so IBM's setup disk is not needed. The CMOS memory is kept in a `.nvr` file next to a saved
  configuration.
- IBM's BIOSes of 06/10/85 and 11/15/85 measure the processor's speed and refuse to run above 6 and 8 MHz.
- 720K drives need the 06/10/85 BIOS or later and 1.44M drives the 11/15/85 one. Atlas 286 supports all types.
- With Atlas 286, Del enters its setup and F10 the boot menu.

### Hard disks

Create an image with **Disks > New Hard Disk Image**, attach it under **Settings > Disks**, then run `FDISK` and
`FORMAT` in DOS. Images are plain sector dumps. The PC and PC/XT need 17 sectors per track.

- The 1981 PC BIOSes do not look for adapter ROMs. To use a hard disk in the PC, choose the 10/27/82 BIOS.
- The adapter's ROM knows four drive types: 306x4, 612x4, 615x4 and 306x8. For any other geometry fluxBox changes a
  drive table entry in its in-memory copy of the ROM.
- IBM's AT BIOSes work the same way: if their table of drive types has no match, fluxBox changes the entry of an
  unused type in memory. They can use up to 1024 cylinders. Atlas 286 asks the drive itself.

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

The unit tests and the Atlas 286 boot tests always run, as do the GLaBIOS floppy tests if NASM is installed. Three CMake
options enable the rest:

- `-DFLUXBOX_ROM_DIR=<folder>` boots every BIOS revision through its self test into BASIC and exercises the floppy
  controller.
- `-DFLUXBOX_CPU_VECTORS=<file>` checks the CPU against results captured from a real 8088. Create the file from the
  [SingleStepTests/8088](https://github.com/SingleStepTests/8088) `v2` folder with `tests/convert_vectors.py`.
- `-DFLUXBOX_286_VECTORS=<folder>` does the same for the 80286, with the unpacked `.MOO` files of
  [SingleStepTests/80286](https://github.com/SingleStepTests/80286).

`fluxbox-headless` runs a scripted machine without a window; its options are listed at the top of
`tests/headless.cpp`.
