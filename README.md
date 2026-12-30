# fluxBox

A low-level emulator of the 1981 IBM PC (5150), the 1983 IBM PC/XT (5160), the 1984 IBM PC/AT (5170) and generic XT,
286, 386 and 486 clones, written in C++ with Qt 6.

fluxBox emulates the chips and runs a real BIOS on them, either IBM's or an open-source one:
[GLaBIOS](https://glabios.org) for the PC and XT, [Atlas 286](https://barelybooting.com/atlas286/) for the 286
machines, [SeaBIOS](https://www.seabios.org) for the 386 and 486. The 386 also runs Compaq's Deskpro 386 BIOS. No BIOS
call is intercepted or replaced.

| Part | PC, PC/XT and XT clone | PC/AT, generic 286, 386 and 486 |
| --- | --- | --- |
| CPU | Intel 8088 at 4.77 MHz, with undocumented opcodes and a prefetch queue timing model | Intel 80286 with real and protected mode, 6 or 8 MHz on the AT, 6 to 25 MHz on the generic 286; Intel 80386DX with paging and virtual 8086 mode, 16 to 40 MHz; Intel 80486, 25 to 100 MHz; the last two with an optional dynamic recompiler |
| Math coprocessor | Optional Intel 8087, with its interrupt wired to the NMI | Optional Intel 80287 at two thirds of the processor's clock, or 80387 on the 386, with IRQ 13; built into the 80486DX, and missing from the 80486SX |
| System board | 8259 interrupt controller, 8253 timer, 8237 DMA, 8255 ports, DIP switches, PC speaker | Two 8259s, 8254 timer, two 8237s, 8042 keyboard controller, MC146818 clock and CMOS memory, PC speaker |
| Keyboard | 83 keys | 84 keys; 101 keys on the 386 and 486, which can also have a PS/2 mouse |
| Floppy | NEC 765 adapter, up to two drives, 160K to 720K `.img` files | The same with 360K, 1.2M, 720K and 1.44M drives |
| Hard disk | IBM (Xebec) Fixed Disk Adapter, up to two `.img` disks of up to 136 MB | AT fixed disk controller with IDE commands, up to two `.img` disks of up to 528 MB |
| CD-ROM | None | ATAPI drive on the secondary IDE channel, with `.iso` and `.cue`/`.bin` images and CD audio |
| Memory | 16 to 640 KB on the PC, 64 to 640 KB on the PC/XT | 256 KB to 8 MB, up to 64 MB on the 386 and 486 |

Every machine can have:

| Part | Emulation |
| --- | --- |
| Display | MDA or CGA, both driven by a 6845 stepped one character at a time, EGA with 256 KB on an Enhanced Color Display, or VGA with 256 KB |
| Serial ports | COM1 and COM2 (8250), with a Microsoft serial mouse, a file that records the output, or nothing connected |
| Sound card | Sound Blaster 1.0: digital sound by DMA, with ADPCM; the YM3812 (OPL2) of the AdLib; the Game Blaster's two SAA1099s |
| Network card | NE2000, or NE1000 in the PC and XT, with access to the internet through the host |

Not emulated: joysticks, MIDI and sound input, cassette storage, CGA snow, CGA composite colour, Super VGA modes and the
breakpoint registers of the 386 and 486. Serial ports cannot be connected to the host's ports or to a network.
The network card has no collisions, and no overflows: frames wait until there is room for them.
The CD-ROM drive has no DMA, and reads neither discs with several sessions nor the subchannels of CD+G.

## ROM images

IBM's ROMs are copyrighted and not included. Put your copies in a `roms` folder next to the program, or choose a
folder under **Configuration > Settings > ROMs**. An installed 86Box ROM set is found automatically. Files are
recognised by their contents, so names do not matter.

To start without IBM's ROMs, choose **GLaBIOS**, **Atlas 286** or **SeaBIOS** under **Configuration > Settings >
BIOS**. All come with fluxBox and boot from a disk. The **Generic XT clone**, **Generic 286 PC**, **Generic 386 PC** and
**Generic 486 PC** need no IBM ROM to start. Some options still do: Cassette BASIC, a hard disk in a PC or XT, the EGA,
and the VGA in anything but the 386 and 486, because the open-source VGA BIOS needs such a processor. The generic 286 can
also run IBM's AT BIOSes.

| Needed for | ROMs |
| --- | --- |
| IBM PC | BIOS of 04/24/81, 10/19/81 or 10/27/82, and Cassette BASIC C1.00 or C1.10 |
| IBM PC/XT | BIOS of 11/08/82, 01/10/86 or 05/09/86 (two chips) |
| IBM PC/AT | BIOS of 01/10/84, 06/10/85 or 11/15/85 (two chips, U27 and U47) |
| Compaq Deskpro 386 BIOS in the generic 386 | BIOS of 09/04/86, 01/28/88 or 05/10/88 (32 KB), or 04/14/89 (two chips, U11 and U13) |
| Hard disks in the PC and XT | Fixed Disk Adapter BIOS 62X0822 |
| EGA | Enhanced Graphics Adapter BIOS 6277356 |
| VGA, except in the 386 and 486 | BIOS of the IBM PS/2 Display Adapter (8-bit ISA card) |
| Correct font on MDA and CGA | Character ROM 5788005 |

GLaBIOS 0.8.0 is copyright 640KB and contributors, under the GNU GPL v3. Its licence, notices and source are in
[third_party/glabios](third_party/glabios), and in the `glabios` folder of every package.
Atlas 286 0.91 is copyright Tony Atkins, under the MIT licence, in [third_party/atlas286](third_party/atlas286) and the
`atlas286` folder. It is a preview release.
SeaBIOS 1.16.3 is copyright Kevin O'Connor and contributors, under the GNU LGPL v3. fluxBox has a build of its own with
a few changes for a board without PCI. The source, the changes and how to build it are in
[third_party/seabios](third_party/seabios) and the `seabios` folder.
libslirp 4.9.9 is copyright Danny Gasparovski and contributors, under the 3-clause BSD licence, in
[third_party/libslirp](third_party/libslirp) and the `libslirp` folder.

## Using it

1. Open **Configuration > Settings** and choose the machine, memory, display, disks and serial ports.
2. **Machine > Power On**. The power-on self test counts memory at the original speed, which takes about a minute with
   640 KB. **Machine > Speed** shortens the wait.
3. Save the machine with **Configuration > Save**. `fluxBox machine.fluxbox` opens and starts it directly.

Every key the original keyboard has goes to the emulated machine. The host keeps F11 (full screen), F12 (pause),
Ctrl+F11 (release the mouse) and Ctrl+F12 (send Ctrl+Alt+Del). **Machine > Send F11** and **Send F12** are for programs
on the 386 and 486.

### Mouse

Set a serial port to **Microsoft serial mouse** under **Settings > Ports**, or tick **PS/2 mouse** on the 386 or 486, and
load a mouse driver in DOS. Click in the machine's picture to capture the mouse; Ctrl+F11 or the middle button releases
it. DOS drivers reach a PS/2 mouse through the BIOS. SeaBIOS supports that, but Atlas 286 does not, and the Compaq board
has no connector for one.

### Sound Blaster

Tick **Sound Blaster 1.0** under **Settings > Sound**. Any machine can have it. The ports and the interrupt are what the
card's jumpers would set, and programs need to know them; many read `SET BLASTER=A220 I7 D1 T1`. DMA channel 1 is fixed.

- Like the first cards, it plays 8-bit mono sound of up to 23 kHz, one block at a time. Programs that need a Sound Blaster
  2.0, Pro or 16 do not work with it. Its signal processor (DSP) reports version 1.05.
- IRQ 7 is free on every machine. IRQ 5 belongs to the hard disk adapter of the PC and XT, IRQ 3 to COM2, and IRQ 2 to the
  EGA and VGA.

### Network

Tick the card under **Settings > Network**. Machines with 16-bit slots get an NE2000, the others its 8-bit version, the
NE1000. Give the driver the same ports and interrupt, for example `NE2000 0x60 3 0x300` for the Crynwr packet driver.

The card is connected through SLiRP, the same [libslirp](https://gitlab.freedesktop.org/slirp/libslirp) that 86Box and
QEMU use. It needs no driver or administrator rights on your computer: it gives the machine a small network of its own
and passes its connections on, like a home router.

| Address | |
| --- | --- |
| 10.0.2.15 | The machine. DHCP and BOOTP hand it out; to set it by hand, use the netmask 255.255.255.0 |
| 10.0.2.2 | The router. Connections to it reach your computer itself, as 127.0.0.1 |
| 10.0.2.3 | The name server, which asks your computer's |

- TCP and UDP work, over IPv4. `ping` works on Windows. On Linux, other computers only answer if your user may send pings
  (`net.ipv4.ping_group_range`).
- Nobody can connect to the machine from outside, so FTP programs have to use passive mode.
- The machine can reach everything your computer can, including your local network and services that only listen on your
  own computer. To run software that you do not trust, clear **Connect it to the internet through this computer (SLiRP)**.
- IRQ 3 belongs to COM2 if the machine has it. On the 286, 386 and 486, IRQ 10 and 11 are free.

### Math coprocessor

Tick **Coprocessor** on the first page of the settings to fit an 8087, an 80287 in the PC/AT and generic 286,
or an 80387 in the generic 386. In the generic 486 it is part of the processor, which is an 80486SX without it. fluxBox
sets the DIP switch or the CMOS memory to match. Only programs written for a coprocessor get faster.

It is calculated in software with the full 80-bit precision. The 8087 and 80287 behave like Intel's chips before the
387: for example, they have no `FSIN`, and infinity has no sign until a program selects affine mode. Results are
rounded correctly, so the last digit of a logarithm or tangent can differ from the real chip's.

### PC/AT and the 286, 386 and 486 clones

- fluxBox writes the drives, memory and display you chose into the CMOS memory at every power-on, and sets the clock
  from the host, so IBM's setup disk is not needed. The CMOS memory is kept in a `.nvr` file next to a saved
  configuration.
- IBM's BIOSes of 06/10/85 and 11/15/85 measure the processor's speed and refuse to run above 6 and 8 MHz.
- 720K drives need the 06/10/85 BIOS or later and 1.44M drives the 11/15/85 one. Atlas 286 supports all types.
- With Atlas 286, Del enters its setup and F10 the boot menu. With SeaBIOS, Esc opens the boot menu.

### Generic 386 and 486

- **SeaBIOS** needs 1 MB of memory or more and a VGA or EGA. **Atlas 286** also runs on the 386, with any display and up
  to 8 MB.
- The **80486** has its own instructions, alignment checks and write protection, and `CPUID`. It is an 80486DX or SX at 25
  and 33 MHz, a DX2 or SX2 at 50 and 66 MHz and a DX4 at 100 MHz. Its cache is not emulated: every instruction takes the
  time that it would with everything in the cache, so programs that use a lot of memory run faster than on a real one.
- **Compaq Deskpro 386** BIOSes are experimental and need ROM images. Choosing one also gives the board that machine's
  memory controller, with 1 to 8 MB of memory. The BIOS of 09/04/86 cannot start from 1.44M drives. Not emulated: the
  second timer that slows the processor down for old games, and the choice of which memory board answers where.
- An empty floppy drive delays starting from the hard disk by about two seconds.
- The board has no chipset registers, no cache and no PCI bus. A **custom BIOS** taken from a real 386 board usually
  stops early, because it was made for that board's chipset.
- **Recompiler**, under **Settings > System**, translates 80386 and 80486 code into code for the host's processor, so that
  emulation takes less of the host's time. It is off by default and needs an x86-64 host. Instructions take the same
  number of clocks as without it, but interrupts may arrive a few microseconds later.

### Hard disks

Create an image with **Disks > New Hard Disk Image**, attach it under **Settings > Disks**, then run `FDISK` and
`FORMAT` in DOS. Images are plain sector dumps. The PC and PC/XT need 17 sectors per track.

- The 1981 PC BIOSes do not look for adapter ROMs. To use a hard disk in the PC, choose the 10/27/82 BIOS.
- The adapter's ROM knows four drive types: 306x4, 612x4, 615x4 and 306x8. For any other geometry fluxBox changes a
  drive table entry in its in-memory copy of the ROM.
- IBM's AT BIOSes work the same way: if their table of drive types has no match, fluxBox changes the entry of an
  unused type in memory. They can use up to 1024 cylinders. Atlas 286 asks the drive itself.

### CD-ROM

Tick the drive under **Settings > Disks**. The PC/AT and the 286, 386 and 486 can have one; the PC, the PC/XT and
the XT clone cannot. Change discs under **Disks > CD-ROM**, or drop an `.iso` or `.cue` file on the machine's picture.

- The drive takes `.iso` files, `.cue` sheets with their `.bin` files, and single `.bin` files. Sheets that name WAVE or
  MP3 files do not work.
- DOS needs a driver for ATAPI drives and `MSCDEX` or `SHSUCDX`. `XCDROM.SYS` with `SHSUCDX`, both part of FreeDOS 1.0,
  is known to work on the 386 and 486. The drive uses the ports 170h to 177h and 376h, and IRQ 15.
- With SeaBIOS, the 386 and 486 also start from CDs. The order is diskette, CD, hard disk; Esc opens the boot menu.
- CD audio is mixed down to mono, like all sound here.
- A network card at 360h would use the same port 376h, so choose other ports for it.

### Configuration files

`.fluxbox` files are JSON. Paths inside the same folder are stored relative to the file, so a folder containing a
machine and its disks can be moved.

## Building

Requires CMake 3.21, a C and C++20 compiler and Qt 6.4 or later. Qt Multimedia is optional; without it there is no sound.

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

The unit tests and the boot tests of Atlas 286 and SeaBIOS always run, as do the GLaBIOS floppy tests if NASM is
installed. The `recompiler` tests run random programs on the 80386 and 80486 interpreter and the recompiler and compare the
results. The `network` tests use connections within your computer. With the GNU tools, the `devices` tests start a disk
that tries the PS/2 mouse, the keyboard, the network card and the Sound Blaster. The `cdrom` tests check the CD-ROM
drive, and with the same tools start a CD that reads itself and plays a sound track.
CMake options enable the rest:

- `-DFLUXBOX_ROM_DIR=<folder>` boots every BIOS revision through its self test into BASIC and exercises the floppy
  controller.
- `-DFLUXBOX_CPU_VECTORS=<file>` checks the CPU against results captured from a real 8088. Create the file from the
  [SingleStepTests/8088](https://github.com/SingleStepTests/8088) `v2` folder with `tests/convert_vectors.py`.
- `-DFLUXBOX_286_VECTORS=<folder>` does the same for the 80286, with the unpacked `.MOO` files of
  [SingleStepTests/80286](https://github.com/SingleStepTests/80286).
- `-DFLUXBOX_386_VECTORS=<folder>` does it for the 80386, with
  [SingleStepTests/80386](https://github.com/SingleStepTests/80386).
- `-DFLUXBOX_TEST386=<file>` runs [test386.asm](https://github.com/barotto/test386.asm) in place of the BIOS. Assemble it
  with `POST_PORT` set to `0x80`.
- `-DFLUXBOX_VGA_ROM=<file>`, together with `FLUXBOX_ROM_DIR`, boots the older machines with a VGA.

`fluxbox-headless` runs a scripted machine without a window; its options are listed at the top of
`tests/headless.cpp`.

## AI disclaimer

fluxBox is entirely vibe-coded: its code and tests were written by [Claude](https://claude.com/claude-code), Anthropic's AI
assistant, from a person's prompts. AI-written code can contain mistakes, so check anything you rely on, and keep
backups of disk images you care about.
