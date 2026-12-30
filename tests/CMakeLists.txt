# Everything here runs without IBM ROMs unless FLUXBOX_ROM_DIR is set.
set(FLUXBOX_ROM_DIR "" CACHE PATH "Folder with IBM ROM images; enables the boot tests")
set(FLUXBOX_CPU_VECTORS "" CACHE FILEPATH "Output of convert_vectors.py; enables the CPU vector test")
set(FLUXBOX_286_VECTORS "" CACHE PATH "Folder with unpacked 80286 .MOO files from SingleStepTests; enables the 80286 vector test")
set(FLUXBOX_386_VECTORS "" CACHE PATH "Folder with unpacked 80386 .MOO files from SingleStepTests; enables the 80386 vector test")
set(FLUXBOX_TEST386 "" CACHE FILEPATH "test386.bin, assembled with POST_PORT 0x80; enables the test386 run")
set(FLUXBOX_VGA_ROM "" CACHE FILEPATH "ROM of IBM's VGA; with FLUXBOX_ROM_DIR it enables the boot tests with a VGA")

add_executable(unit_tests unit_tests.cpp)
target_link_libraries(unit_tests PRIVATE fluxbox-ui)
target_compile_definitions(unit_tests PRIVATE FLUXBOX_SEABIOS_DIR="${CMAKE_SOURCE_DIR}/third_party/seabios")
add_test(NAME unit COMMAND unit_tests)

add_executable(window_tests window_tests.cpp)
target_link_libraries(window_tests PRIVATE fluxbox-ui)
target_compile_definitions(window_tests PRIVATE FLUXBOX_THIRD_PARTY_DIR="${CMAKE_SOURCE_DIR}/third_party")
foreach(name typing declined-restart rejected-floppy saved-floppy dropped-floppy cmos-file cd)
    add_test(NAME window-${name} COMMAND window_tests ${name})
    set_tests_properties(window-${name} PROPERTIES TIMEOUT 60)
endforeach()

add_executable(network_test network_test.cpp)
target_link_libraries(network_test PRIVATE fluxbox-core)
foreach(name card link packets tcp closing)
    add_test(NAME network-${name} COMMAND network_test ${name})
    set_tests_properties(network-${name} PROPERTIES TIMEOUT 120)
endforeach()

add_executable(cdrom_test cdrom_test.cpp)
target_link_libraries(cdrom_test PRIVATE fluxbox-core)
foreach(name images interface commands sound)
    add_test(NAME cdrom-${name} COMMAND cdrom_test ${name})
    set_tests_properties(cdrom-${name} PROPERTIES TIMEOUT 60)
endforeach()

add_executable(cpu_vectors cpu_vectors.cpp)
target_link_libraries(cpu_vectors PRIVATE fluxbox-core)
if(FLUXBOX_CPU_VECTORS)
    add_test(NAME cpu-vectors COMMAND cpu_vectors ${FLUXBOX_CPU_VECTORS})
endif()

add_executable(cpu286_vectors cpu286_vectors.cpp)
target_link_libraries(cpu286_vectors PRIVATE fluxbox-core)
if(FLUXBOX_286_VECTORS)
    add_test(NAME cpu286-vectors COMMAND cpu286_vectors ${FLUXBOX_286_VECTORS})
endif()

add_executable(cpu386_vectors cpu386_vectors.cpp)
target_link_libraries(cpu386_vectors PRIVATE fluxbox-core)
if(FLUXBOX_386_VECTORS)
    add_test(NAME cpu386-vectors COMMAND cpu386_vectors ${FLUXBOX_386_VECTORS})
endif()

# Random programs, on the interpreter and the recompiler at once.
add_executable(recompiler_test recompiler_test.cpp)
target_link_libraries(recompiler_test PRIVATE fluxbox-core)
foreach(mode real flat segments paging user)
    foreach(cpu 386 486)
        add_test(NAME recompiler-${cpu}-${mode} COMMAND recompiler_test --cpu ${cpu} --mode ${mode} --programs 250)
    endforeach()
endforeach()

add_executable(fluxbox-headless headless.cpp)
target_link_libraries(fluxbox-headless PRIVATE fluxbox-core)

# With --fpu among a machine's options, its BIOS has to find the coprocessor.
function(expected_fpu out)
    if("--fpu" IN_LIST ARGN)
        set(${out} expect-fpu=1 PARENT_SCOPE)
    else()
        set(${out} expect-fpu=0 PARENT_SCOPE)
    endif()
endfunction()

# Atlas 286 is in the repository, too. Its power-on test exercises protected mode,
# the A20 gate, the timers, the clock and the diskette controller.
function(add_atlas_test name)
    expected_fpu(fpu ${ARGN})
    add_test(NAME atlas-${name} COMMAND fluxbox-headless --roms ${CMAKE_SOURCE_DIR}/third_party/atlas286 ${ARGN}
        "until=CMOS settings valid@30" "until=16 cycles verified@30" "until=step test passed@30"
        "until=No bootable disk@30" ${fpu})
    set_tests_properties(atlas-${name} PROPERTIES TIMEOUT 120)
endfunction()
add_atlas_test(286-cga --286 --cga)
add_atlas_test(286-fast --286 --fpu --mhz 25 --ram 4096 --mda --drives 2)
add_atlas_test(386-cga --386 --bios atlas-286 --cga)
add_atlas_test(386-fast --386 --bios atlas-286 --fpu --mhz 40 --ram 8192 --mda --drives 2)
add_atlas_test(386-recompiler --386 --recompiler --bios atlas-286 --fpu --cga)
add_atlas_test(at-256k --at --bios atlas-at --ram 256 --mda --mouse 1)
add_atlas_test(at-2048k --at --bios atlas-at --ram 2048 --cga)

# SeaBIOS, from the repository as well, runs in 32-bit protected mode and starts the
# VGA's ROM. Without disks it ends in an error message; then the machine warm-boots.
function(add_seabios_test name)
    expected_fpu(fpu ${ARGN})
    add_test(NAME seabios-${name} COMMAND fluxbox-headless --roms ${CMAKE_SOURCE_DIR}/third_party/seabios
        --vga ${ARGN} "until=SeaBIOS (version@10" "until=No bootable device@20" expect-ram=639 ${fpu}
        ctrl-alt-del wait=1 "until=No bootable device@20")
    set_tests_properties(seabios-${name} PROPERTIES TIMEOUT 120)
endfunction()
add_seabios_test(1m-16mhz --386 --ram 1024 --mhz 16)
add_seabios_test(64m-40mhz --386 --ram 65536 --mhz 40 --fpu --drives 2)
add_seabios_test(no-floppy --386 --ram 4096 --drives 0)
add_seabios_test(recompiler-1m-16mhz --386 --recompiler --ram 1024 --mhz 16)
add_seabios_test(recompiler-64m-40mhz --386 --recompiler --ram 65536 --mhz 40 --fpu --drives 2)
add_seabios_test(486sx --486 --ram 1024 --mhz 25 --ps2-mouse)
add_seabios_test(486dx4 --486 --ram 65536 --mhz 100 --fpu --drives 2 --sb 220,5 --net 320,11)
add_seabios_test(recompiler-486sx --486 --recompiler --ram 1024 --mhz 25 --ps2-mouse)
add_seabios_test(recompiler-486dx4 --486 --recompiler --ram 65536 --mhz 100 --fpu --drives 2 --sb 220,5)

# A disk that tries the PS/2 mouse, the 101-key keyboard, the network card and the Sound Blaster. It needs
# the GNU tools, but no linker.
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_OBJCOPY AND CMAKE_SYSTEM_PROCESSOR MATCHES "AMD64|x86_64")
    set(devices ${CMAKE_CURRENT_BINARY_DIR}/devices_test)
    add_custom_command(OUTPUT ${devices}.img
        COMMAND ${CMAKE_CXX_COMPILER} -c -x assembler -o ${devices}.o ${CMAKE_CURRENT_SOURCE_DIR}/devices_test.s
        COMMAND ${CMAKE_OBJCOPY} -O binary -j .text --pad-to 1474560 ${devices}.o ${devices}.img
        DEPENDS devices_test.s VERBATIM)
    add_custom_target(devices_test_image ALL DEPENDS ${devices}.img)
    function(add_devices_test name)
        add_test(NAME devices-${name} COMMAND fluxbox-headless --roms ${CMAKE_SOURCE_DIR}/third_party/seabios
            --vga --ps2-mouse --sb 220,7 --net 300,10 --drive-type 1440 --fda ${devices}.img ${ARGN}
            "until=MOUSE READY@20" mouse=5,-3,1 "until=MOUSE READY 09 05 03@5"
            "until=KEYS@5" key=148 key=57 "until=KEYS 48 E0 85 00@5"
            "until=NET 00 00 1B 46 4C 58 ANSWER 01 44 52 55 0A 00 02 02@5"
            "until=SOUND AA 01 05 PLAYED@5" until=DONE@5 expect-sound)
        set_tests_properties(devices-${name} PROPERTIES TIMEOUT 120)
    endfunction()
    add_devices_test(486 --486)
    add_devices_test(486-recompiler --486 --recompiler --mhz 100 --fpu)
endif()

# A CD that boots, reads itself, plays its sound track and watches what happens to the disc. It needs the
# same tools.
if(TARGET devices_test_image)
    set(cd ${CMAKE_CURRENT_BINARY_DIR}/cdrom_test)
    add_custom_command(OUTPUT ${cd}.iso ${cd}.snd
        COMMAND ${CMAKE_CXX_COMPILER} -c -x assembler -o ${cd}.o ${CMAKE_CURRENT_SOURCE_DIR}/cdrom_test.s
        COMMAND ${CMAKE_OBJCOPY} -O binary -j .text ${cd}.o ${cd}.iso
        COMMAND ${CMAKE_OBJCOPY} -O binary -j .data ${cd}.o ${cd}.snd
        DEPENDS cdrom_test.s VERBATIM)
    file(WRITE ${cd}.cue "FILE cdrom_test.iso BINARY\n  TRACK 01 MODE1/2048\n    INDEX 01 00:00:00\n"
        "FILE cdrom_test.snd BINARY\n  TRACK 02 AUDIO\n    INDEX 01 00:00:00\n")
    add_custom_target(cdrom_test_image ALL DEPENDS ${cd}.iso ${cd}.snd)
    function(add_cdrom_test name)
        add_test(NAME cdrom-${name} COMMAND fluxbox-headless --roms ${CMAKE_SOURCE_DIR}/third_party/seabios
            --vga --cd ${cd}.cue ${ARGN} "until=READ BY BIOS@30" "until=READ BY PACKET, NEXT 50 03@5"
            "until=PLAY 00 1B 50@5" until=DISC@5 expect-sound eject-cd "until=DISC 02 3A@5" cd=${cd}.iso
            "until=DISC 02 3A 06 28 00 00@5")
        set_tests_properties(cdrom-${name} PROPERTIES TIMEOUT 120)
    endfunction()
    add_cdrom_test(386 --386 --ram 1024 --drives 0)
    add_cdrom_test(486 --486)
    add_cdrom_test(486-recompiler --486 --recompiler --mhz 100 --fpu --sb 220,7)
endif()

# test386.asm (github.com/barotto/test386.asm) takes the place of the BIOS.
if(FLUXBOX_TEST386)
    add_test(NAME test386 COMMAND fluxbox-headless --roms ${CMAKE_SOURCE_DIR}/third_party/seabios
        --386 --vga --ram 4096 --bios-file ${FLUXBOX_TEST386} wait=30 expect-post=FF)
    add_test(NAME test386-recompiler COMMAND fluxbox-headless --roms ${CMAKE_SOURCE_DIR}/third_party/seabios
        --386 --recompiler --vga --ram 4096 --bios-file ${FLUXBOX_TEST386} wait=30 expect-post=FF)
endif()

# The floppy test boots its own disk (needs NASM). With GLaBIOS, which is in the
# repository, it runs without any other ROM.
find_program(NASM nasm)
if(NASM)
    add_custom_command(OUTPUT floppy_test.img
        COMMAND ${NASM} -f bin -o floppy_test.img ${CMAKE_CURRENT_SOURCE_DIR}/floppy_test.asm
        DEPENDS floppy_test.asm VERBATIM)
    add_custom_target(floppy_test_image ALL DEPENDS floppy_test.img)
    function(add_floppy_test name roms machine)
        add_test(NAME floppy-${name} COMMAND ${CMAKE_COMMAND}
            -DHEADLESS=$<TARGET_FILE:fluxbox-headless> -DROMS=${roms} -DMACHINE=${machine} -DNAME=${name}
            ${ARGN} -DIMAGE=${CMAKE_CURRENT_BINARY_DIR}/floppy_test.img
            -P ${CMAKE_CURRENT_SOURCE_DIR}/floppy_test.cmake)
    endfunction()
    foreach(machine pc xt clone)
        add_floppy_test(glabios-${machine} ${CMAKE_SOURCE_DIR}/third_party/glabios ${machine}
            -DBIOS=glabios-${machine})
    endforeach()
endif()

if(FLUXBOX_ROM_DIR)
    # Each test cold-boots into Cassette BASIC through the real power-on self
    # test, then runs a program and warm-boots.
    function(add_boot_test name ram)
        expected_fpu(fpu ${ARGN})
        add_test(NAME boot-${name} COMMAND fluxbox-headless --roms ${FLUXBOX_ROM_DIR} ${ARGN} --ram ${ram}
            until=Ok@200 expect-ram=${ram} ${fpu}
            "type=PRINT 355/113\\n" until=3.141593@5
            ctrl-alt-del wait=2 until=Ok@60)
        set_tests_properties(boot-${name} PROPERTIES TIMEOUT 120)
    endfunction()
    if(NASM)
        foreach(machine pc xt)
            add_floppy_test(${machine} ${FLUXBOX_ROM_DIR} ${machine})
        endforeach()
    endif()

    # Compaq's BIOS has no BASIC to start.
    function(add_compaq_test name)
        expected_fpu(fpu ${ARGN})
        add_test(NAME compaq-${name} COMMAND fluxbox-headless --roms ${FLUXBOX_ROM_DIR} --386 ${ARGN} --cga
            "until=Non-System disk@90" expect-ram=640 ${fpu} ctrl-alt-del wait=3 "until=Non-System disk@90")
        set_tests_properties(compaq-${name} PROPERTIES TIMEOUT 120)
    endfunction()
    add_compaq_test(1986-09-04 --bios compaq-1986-09-04 --ram 1024)
    add_compaq_test(1988-01-28 --bios compaq-1988-01-28 --ram 2048)
    add_compaq_test(1988-05-10-fpu --bios compaq-1988-05-10 --ram 4096 --fpu)
    add_compaq_test(1989-04-14-recompiler --bios compaq-1989-04-14 --ram 8192 --recompiler)

    add_boot_test(pc-1981-04-24-mda 64 --pc --bios pc-1981-04-24 --mda --drives 0)
    add_boot_test(pc-1981-10-19-16k 16 --pc --cga --drives 0)
    add_boot_test(pc-1981-10-19-cga 256 --pc --cga --drives 0)
    add_boot_test(pc-1981-10-19-max 544 --pc --mda --drives 0)
    add_boot_test(pc-1982-10-27-mda 48 --pc --bios pc-1982-10-27 --mda --drives 0)
    add_boot_test(pc-1982-10-27-max 640 --pc --bios pc-1982-10-27 --cga --drives 0)
    add_boot_test(xt-1982-11-08-cga 256 --xt --cga)
    add_boot_test(xt-1982-11-08-max 640 --xt --mda --drives 2)
    add_boot_test(xt-1986-01-10 640 --xt --bios xt-1986-01-10 --cga)
    add_boot_test(xt-1986-05-09 512 --xt --bios xt-1986-05-09 --mda)
    add_boot_test(xt-1982-11-08-ega 256 --xt --ega --mouse 1)
    add_boot_test(pc-1982-10-27-ega 256 --pc --bios pc-1982-10-27 --ega --drives 0)
    add_boot_test(pc-1981-04-24-8087 64 --pc --bios pc-1981-04-24 --fpu --mda --drives 0)
    add_boot_test(xt-1982-11-08-8087 256 --xt --fpu --cga)
    add_boot_test(xt-1986-05-09-8087 640 --xt --bios xt-1986-05-09 --fpu --cga)
    add_boot_test(at-1984-01-10-80287 512 --at --bios at-1984-01-10 --fpu --cga)
    add_boot_test(at-1985-11-15-80287 640 --at --fpu --mda)
    add_boot_test(at-1984-01-10-cga 256 --at --bios at-1984-01-10 --cga)
    add_boot_test(at-1984-01-10-ega 512 --at --bios at-1984-01-10 --ega --drives 2)
    add_boot_test(at-1985-06-10-mda 640 --at --bios at-1985-06-10 --mda)
    add_boot_test(at-1985-11-15-cga 640 --at --cga)
    add_boot_test(at-1985-11-15-ega 640 --at --ega --mouse 1 --serial 2)
    add_boot_test(286-ibm-bios 640 --286 --bios at-1985-11-15 --cga)
    if(FLUXBOX_VGA_ROM)
        add_boot_test(pc-1982-10-27-vga 256 --pc --bios pc-1982-10-27 --vga --video-bios ${FLUXBOX_VGA_ROM} --drives 0)
        add_boot_test(xt-1982-11-08-vga 256 --xt --vga --video-bios ${FLUXBOX_VGA_ROM})
        add_boot_test(at-1985-11-15-vga 640 --at --vga --video-bios ${FLUXBOX_VGA_ROM})
    endif()
endif()
