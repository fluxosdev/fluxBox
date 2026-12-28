SeaBIOS 1.16.3 - https://www.seabios.org - https://github.com/coreboot/seabios
Built for fluxBox's generic 386 and 486 PCs, with small changes (fluxbox.patch):
  seabios-1.16.3-fluxbox.bin     the system BIOS, 128 KB
  seavgabios-1.16.3-fluxbox.bin  SeaVGABIOS, the ROM of the VGA adapter
The changes: no BSWAP instruction, which came with the 486; a video ROM that is
already in place, as on an ISA card, is started and kept; an empty floppy drive is
given up after 2 seconds, not 25; a coprocessor is reported only if there is one; and
no BIOS32 directory on a board without PCI, because Linux 2.0 crashes on an empty one.
Licence: GNU LGPL v3 (COPYING.LESSER, which adds to the GPL v3 in COPYING).
Corresponding source: seabios-1.16.3.tar.gz, fluxbox.patch and the two config files.

To build them on Linux, unpack the source, then for each config file, in a clean tree:
  patch -p1 < fluxbox.patch
  cp config.seabios .config        (or config.seavgabios)
  make olddefconfig
  make EXTRAVERSION=-fluxbox       (writes out/bios.bin or out/vgabios.bin)
