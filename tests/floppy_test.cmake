# Boots floppy_test.img with a freshly made blank disk in drive B.
set(work ${CMAKE_CURRENT_BINARY_DIR}/floppy-${NAME})
file(MAKE_DIRECTORY ${work})
file(COPY_FILE ${IMAGE} ${work}/boot.img)
# Any 360K file will do as the scratch disk: the test overwrites what it reads.
file(COPY_FILE ${IMAGE} ${work}/scratch.img)
if(BIOS)
    set(bios --bios ${BIOS})
endif()
execute_process(
    COMMAND ${HEADLESS} --roms ${ROMS} --${MACHINE} ${bios} --ram 64 --cga
        --fda ${work}/boot.img --fdb ${work}/scratch.img until=FLOPPY@90 wait=1 until=PASS@1
    RESULT_VARIABLE result)
if(NOT result EQUAL 0)
    message(FATAL_ERROR "floppy test failed")
endif()
