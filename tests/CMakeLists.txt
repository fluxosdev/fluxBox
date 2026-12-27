# Everything here runs without IBM ROMs unless FLUXBOX_ROM_DIR is set.
set(FLUXBOX_ROM_DIR "" CACHE PATH "Folder with IBM ROM images; enables the boot tests")
set(FLUXBOX_CPU_VECTORS "" CACHE FILEPATH "Output of convert_vectors.py; enables the CPU vector test")

add_executable(unit_tests unit_tests.cpp)
target_link_libraries(unit_tests PRIVATE fluxbox-ui)
add_test(NAME unit COMMAND unit_tests)

add_executable(cpu_vectors cpu_vectors.cpp)
target_link_libraries(cpu_vectors PRIVATE fluxbox-core)
if(FLUXBOX_CPU_VECTORS)
    add_test(NAME cpu-vectors COMMAND cpu_vectors ${FLUXBOX_CPU_VECTORS})
endif()

add_executable(fluxbox-headless headless.cpp)
target_link_libraries(fluxbox-headless PRIVATE fluxbox-core)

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
        add_test(NAME boot-${name} COMMAND fluxbox-headless --roms ${FLUXBOX_ROM_DIR} ${ARGN} --ram ${ram}
            until=Ok@200 expect-ram=${ram}
            "type=PRINT 355/113\\n" until=3.141593@5
            ctrl-alt-del wait=2 until=Ok@60)
        set_tests_properties(boot-${name} PROPERTIES TIMEOUT 120)
    endfunction()
    if(NASM)
        foreach(machine pc xt)
            add_floppy_test(${machine} ${FLUXBOX_ROM_DIR} ${machine})
        endforeach()
    endif()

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
endif()
