cmake_minimum_required(VERSION 3.21)
project(fluxBox VERSION 0.1.2 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

include(CTest)

if(MSVC)
    add_compile_options(/W4 /permissive- /utf-8)
    add_compile_definitions(NOMINMAX)
else()
    add_compile_options(-Wall -Wextra)
endif()

# libslirp, the network behind the network card, with a stand-in for GLib.
file(GLOB slirp_sources CONFIGURE_DEPENDS third_party/libslirp/src/*.c)
add_library(slirp STATIC ${slirp_sources})
target_include_directories(slirp PUBLIC third_party/libslirp/src third_party/libslirp/glib)
target_compile_definitions(slirp PUBLIC LIBSLIRP_STATIC PRIVATE BUILDING_LIBSLIRP)
set_target_properties(slirp PROPERTIES C_STANDARD 11)
if(MSVC)
    target_compile_options(slirp PRIVATE /w /UNDEBUG)
else()
    # Its warnings are not ours to correct. Its assertions stay on, as in its own builds.
    target_compile_options(slirp PRIVATE -w -UNDEBUG)
endif()
if(WIN32)
    target_link_libraries(slirp PUBLIC ws2_32 iphlpapi)
elseif(APPLE)
    target_link_libraries(slirp PUBLIC resolv)
endif()

# The emulated hardware. No Qt here, so it can be tested on its own.
add_library(fluxbox-core STATIC
    src/core/cd_image.cpp
    src/core/cdrom_atapi.cpp
    src/core/cmos_rtc.cpp
    src/core/config.cpp
    src/core/cpu286.cpp
    src/core/cpu386.cpp
    src/core/cpu8088.cpp
    src/core/crtc6845.cpp
    src/core/disk_image.cpp
    src/core/dma8237.cpp
    src/core/ega.cpp
    src/core/fdc765.cpp
    src/core/fpu8087.cpp
    src/core/hdc_ata.cpp
    src/core/hdc_xebec.cpp
    src/core/kbc8042.cpp
    src/core/keyboard.cpp
    src/core/machine.cpp
    src/core/ne2000.cpp
    src/core/opl2.cpp
    src/core/pic8259.cpp
    src/core/pit8253.cpp
    src/core/ps2_mouse.cpp
    src/core/recompiler386.cpp
    src/core/roms.cpp
    src/core/saa1099.cpp
    src/core/serial_devices.cpp
    src/core/slirp_network.cpp
    src/core/sound_blaster.cpp
    src/core/uart8250.cpp
    src/core/vga.cpp
    src/core/video.cpp
)
target_include_directories(fluxbox-core PUBLIC src)
target_link_libraries(fluxbox-core PRIVATE slirp)
if(NOT MSVC)
    # Without any optimization the 286, 386 and 486 run slower than the real ones.
    target_compile_options(fluxbox-core PRIVATE $<$<CONFIG:Debug>:-Og>)
endif()

find_package(Qt6 6.4 REQUIRED COMPONENTS Widgets)
find_package(Qt6 QUIET OPTIONAL_COMPONENTS Multimedia)
qt_standard_project_setup()

# Everything except main(), shared with the tests.
qt_add_library(fluxbox-ui STATIC
    src/ui/audio_output.cpp src/ui/audio_output.h
    src/ui/config_file.cpp src/ui/config_file.h
    src/ui/disk_dialogs.cpp src/ui/disk_dialogs.h
    src/ui/emulator_thread.cpp src/ui/emulator_thread.h
    src/ui/keymap.cpp src/ui/keymap.h
    src/ui/main_window.cpp src/ui/main_window.h
    src/ui/portable.h
    src/ui/rom_finder.cpp src/ui/rom_finder.h
    src/ui/screen_widget.cpp src/ui/screen_widget.h
    src/ui/settings_dialog.cpp src/ui/settings_dialog.h
)
target_link_libraries(fluxbox-ui PUBLIC fluxbox-core Qt6::Widgets)
if(Qt6Multimedia_FOUND)
    target_link_libraries(fluxbox-ui PRIVATE Qt6::Multimedia)
    target_compile_definitions(fluxbox-ui PRIVATE FLUXBOX_AUDIO)
else()
    message(STATUS "Qt Multimedia not found: building without sound")
endif()

qt_add_executable(fluxBox WIN32 src/main.cpp resources/fluxbox.qrc)
target_link_libraries(fluxBox PRIVATE fluxbox-ui)
target_compile_definitions(fluxBox PRIVATE FLUXBOX_VERSION="${PROJECT_VERSION}")
if(WIN32)
    target_sources(fluxBox PRIVATE resources/fluxbox.rc)
    target_link_libraries(fluxBox PRIVATE winmm)
endif()
set_target_properties(fluxBox PROPERTIES AUTORCC ON)

# Three open-source BIOSes ship next to the program: GLaBIOS (GPLv3) for the PC and
# XT, Atlas 286 (MIT) for the 286 machines and SeaBIOS (LGPLv3) for the 386 and 486. The first
# and the last have to travel with their licence texts and their source. libslirp, which is part of
# the program, only needs its licence (BSD) there.
set(glabios ${CMAKE_SOURCE_DIR}/third_party/glabios)
set(atlas286 ${CMAKE_SOURCE_DIR}/third_party/atlas286)
set(seabios ${CMAKE_SOURCE_DIR}/third_party/seabios)
set(slirp_licence ${CMAKE_SOURCE_DIR}/third_party/libslirp/LICENSE ${CMAKE_SOURCE_DIR}/third_party/libslirp/COPYRIGHT
    ${CMAKE_SOURCE_DIR}/third_party/libslirp/README.txt)
add_custom_command(TARGET fluxBox POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${glabios} $<TARGET_FILE_DIR:fluxBox>/glabios
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${atlas286} $<TARGET_FILE_DIR:fluxBox>/atlas286
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${seabios} $<TARGET_FILE_DIR:fluxBox>/seabios
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:fluxBox>/libslirp
    COMMAND ${CMAKE_COMMAND} -E copy ${slirp_licence} $<TARGET_FILE_DIR:fluxBox>/libslirp
    VERBATIM)

# Windows packages: "cmake --build build --target portable" makes a zip, and
# "--target installer" makes a setup program (needs NSIS).
if(WIN32)
    set(files ${CMAKE_BINARY_DIR}/package/files)     # the program and its DLLs
    add_custom_target(package-files
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${files}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${files}
        COMMAND ${CMAKE_COMMAND} -E copy $<TARGET_FILE:fluxBox> ${files}
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${glabios} ${files}/glabios
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${atlas286} ${files}/atlas286
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${seabios} ${files}/seabios
        COMMAND ${CMAKE_COMMAND} -E make_directory ${files}/libslirp
        COMMAND ${CMAKE_COMMAND} -E copy ${slirp_licence} ${files}/libslirp
        COMMAND Qt6::windeployqt --no-translations --compiler-runtime ${files}/fluxBox.exe
        DEPENDS fluxBox
        VERBATIM)

    set(portable ${CMAKE_BINARY_DIR}/package/portable)
    add_custom_target(portable
        COMMAND ${CMAKE_COMMAND} -E rm -rf ${portable}
        COMMAND ${CMAKE_COMMAND} -E copy_directory ${files} ${portable}/fluxBox
        COMMAND ${CMAKE_COMMAND} -E make_directory ${portable}/fluxBox/roms
        COMMAND ${CMAKE_COMMAND} -E touch ${portable}/fluxBox/portable.txt
        COMMAND ${CMAKE_COMMAND} -E chdir ${portable} ${CMAKE_COMMAND} -E tar cf
            ${CMAKE_BINARY_DIR}/fluxbox-v${PROJECT_VERSION}-portable-win64.zip --format=zip fluxBox
        VERBATIM)
    add_dependencies(portable package-files)

    find_program(MAKENSIS makensis HINTS "$ENV{ProgramFiles\(x86\)}/NSIS" "$ENV{ProgramFiles}/NSIS")
    if(MAKENSIS)
        set(removal ${CMAKE_BINARY_DIR}/package/uninstall_files.nsh)
        file(TO_NATIVE_PATH "${files}" files_native)
        file(TO_NATIVE_PATH "${removal}" removal_native)
        add_custom_target(installer
            COMMAND ${CMAKE_COMMAND} -DSTAGE=${files} -DOUTPUT=${removal}
                -P ${CMAKE_SOURCE_DIR}/installer/uninstall_list.cmake
            COMMAND ${MAKENSIS} -V2 -DVERSION=${PROJECT_VERSION} -DSTAGE=${files_native} -DFILES=${removal_native}
                -DICON=${CMAKE_SOURCE_DIR}/resources/fluxbox.ico
                -DOUTPUT=${CMAKE_BINARY_DIR}/fluxbox-v${PROJECT_VERSION}-setup-win64.exe
                ${CMAKE_SOURCE_DIR}/installer/fluxbox.nsi
            VERBATIM)
        add_dependencies(installer package-files)
    else()
        message(STATUS "NSIS not found: no installer target")
    endif()
endif()

include(GNUInstallDirs)
install(TARGETS fluxBox)
if(WIN32)
    install(DIRECTORY ${glabios} ${atlas286} ${seabios} DESTINATION ${CMAKE_INSTALL_BINDIR})
    install(FILES ${slirp_licence} DESTINATION ${CMAKE_INSTALL_BINDIR}/libslirp)
else()
    install(DIRECTORY ${glabios} ${atlas286} ${seabios} DESTINATION ${CMAKE_INSTALL_DATADIR}/fluxbox)
    install(FILES ${slirp_licence} DESTINATION ${CMAKE_INSTALL_DATADIR}/fluxbox/libslirp)
endif()
qt_generate_deploy_app_script(TARGET fluxBox OUTPUT_SCRIPT deploy_script NO_UNSUPPORTED_PLATFORM_ERROR)
install(SCRIPT ${deploy_script})

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()
