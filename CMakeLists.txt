cmake_minimum_required(VERSION 3.20)
project(bmdebug VERSION 0.1.7 LANGUAGES CXX) # of the next release
if(WIN32)
    enable_language(RC)
endif()

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "" FORCE)
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
add_compile_options(-Wall -Wextra -Wpedantic -Wshadow)

find_package(PkgConfig REQUIRED)
pkg_check_modules(LIBUSB REQUIRED IMPORTED_TARGET libusb-1.0)
pkg_check_modules(LIBDWARF REQUIRED IMPORTED_TARGET libdwarf>=0.12)
find_package(Threads REQUIRED)

# Probe and ELF access. No GUI dependency belongs in here.
add_library(probe STATIC probe/cmsis_dap.cpp probe/debug_port.cpp probe/mem_ap.cpp probe/riscv_memory.cpp probe/riscv_debug.cpp probe/elf_file.cpp probe/elf_symbols.cpp probe/dwarf_file.cpp
            probe/variables.cpp probe/values.cpp probe/watcher.cpp probe/rtos.cpp probe/freertos.cpp probe/threadx.cpp probe/rtx.cpp probe/zephyr.cpp probe/faults.cpp probe/saved_context.cpp probe/flash.cpp probe/definitions.cpp probe/stages.cpp probe/live_sampler.cpp probe/stream.cpp probe/rtt.cpp probe/sysview.cpp
            probe/core_debug.cpp probe/gdb_server.cpp probe/gdb_remote.cpp probe/swd_bits.cpp probe/tcp_socket.cpp probe/pause.cpp
            probe/esp_jtag.cpp probe/esp_image.cpp probe/serial_port.cpp probe/jlink.cpp probe/usb_probe.cpp probe/connection.cpp probe/core_file.cpp probe/source_lines.cpp probe/code_index.cpp probe/code_exits.cpp probe/log.cpp probe/swo.cpp)
target_include_directories(probe PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(probe PRIVATE PkgConfig::LIBUSB PkgConfig::LIBDWARF PUBLIC Threads::Threads)
if(WIN32)
    target_compile_definitions(probe PUBLIC NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
    target_link_libraries(probe PRIVATE ws2_32 setupapi cfgmgr32)
    # Every program gets the manifest, as file names are UTF-8.
    target_sources(probe INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows.rc)
endif()

add_executable(sampler tools/sampler.cpp)
target_link_libraries(sampler PRIVATE probe)

find_package(Qt6 REQUIRED COMPONENTS Network Widgets)
qt_standard_project_setup()
find_package(ZLIB REQUIRED) # CMSIS packs are zip files
# What scripts need too, without a window.
add_library(core STATIC app/expression.cpp app/packs.cpp app/zip_file.cpp app/script_host.cpp app/history.cpp app/profile.cpp app/task_load.cpp app/event_log.cpp)
target_link_libraries(core PUBLIC probe Qt6::Core PRIVATE ZLIB::ZLIB)
add_executable(bmdebug-cli tools/bmdebug_cli.cpp)
target_link_libraries(bmdebug-cli PRIVATE core)
# For chips that no CMSIS pack covers.
qt_add_resources(core packs PREFIX /bmdebug BASE app FILES app/packs/rp2350/bmdebug.RP2350.pdsc app/packs/rp2350/routines.FLM app/packs/rp2350/routines-riscv.FLM
    app/packs/esp32c6/bmdebug.ESP32-C6.pdsc app/packs/esp32c6/routines.FLM app/packs/esp32c6/esp32c6.svd)
add_library(gui STATIC app/recording.cpp app/event_panel.cpp app/plot_widget.cpp app/variable_model.cpp app/variable_panel.cpp app/task_panel.cpp app/measure.cpp app/path_map.cpp app/path_dialog.cpp app/registers.cpp app/register_panel.cpp app/terminal_panel.cpp app/profile_panel.cpp app/probe_box.cpp app/memory_panel.cpp app/disassembly_panel.cpp app/instructions.cpp app/fault_dialog.cpp app/swo_dialog.cpp app/fault_view.cpp app/cpu_panel.cpp app/programs.cpp app/snapshots.cpp app/projects.cpp app/main_area.cpp app/code_lists.cpp app/script_server.cpp app/window_scripts.cpp app/chip_dialog.cpp app/log_panel.cpp app/traffic_panel.cpp app/icons.cpp app/new_project_dialog.cpp app/expression_list.cpp app/xy_widget.cpp app/breakpoint_panel.cpp app/spectrum.cpp app/csv.cpp
            app/spectrum_widget.cpp app/main_window.cpp app/plot_hint.cpp app/mi.cpp app/gdb_session.cpp app/source_view.cpp
            app/debugger.cpp)
target_include_directories(gui PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(gui PUBLIC core Qt6::Network Qt6::Widgets)
# Which commit this is, for the log. Looked up again after each commit.
set(BMDEBUG_VERSION "${PROJECT_VERSION}") # without Git
find_package(Git QUIET)
if(GIT_FOUND AND EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/.git)
    execute_process(COMMAND ${GIT_EXECUTABLE} log -1 --format=%h,\ %cs WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
                    OUTPUT_VARIABLE commit OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
    if(commit)
        set(BMDEBUG_VERSION "${commit}")
    endif()
    if(EXISTS ${CMAKE_CURRENT_SOURCE_DIR}/.git/logs/HEAD)
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/.git/logs/HEAD)
    endif()
endif()
set_source_files_properties(app/log_panel.cpp PROPERTIES COMPILE_DEFINITIONS "BMDEBUG_VERSION=\"${BMDEBUG_VERSION}\"")

# Colours in the source view are optional.
find_package(KF6SyntaxHighlighting QUIET)
if(KF6SyntaxHighlighting_FOUND)
    target_compile_definitions(gui PRIVATE HAVE_SYNTAX_HIGHLIGHTING)
    target_link_libraries(gui PRIVATE KF6::SyntaxHighlighting)
    qt_add_resources(gui syntax PREFIX /bmdebug BASE app FILES app/syntax/alloy.xml app/syntax/jai.xml)
elseif(WIN32)
    message(NOTICE "No colours in the source view, as KSyntaxHighlighting is missing. In MSYS2: pacman -S mingw-w64-ucrt-x86_64-syntax-highlighting, then configure again")
else()
    message(NOTICE "No colours in the source view, as KSyntaxHighlighting (KF6) is missing")
endif()
add_executable(bmdebug app/main.cpp)
set_target_properties(bmdebug PROPERTIES WIN32_EXECUTABLE ON) # no console
target_link_libraries(bmdebug PRIVATE gui)
# Drawn in bmdebug.svg. The others are made from it, so that nothing needs Qt SVG.
foreach(size 16 24 32 48 64 128 256)
    list(APPEND icons app/icon/${size}.png)
endforeach()
qt_add_resources(bmdebug icon PREFIX / BASE app FILES ${icons})
if(WIN32)
    target_sources(bmdebug PRIVATE cmake/icon.rc)
endif()

include(GNUInstallDirs)
set(BMDEBUG_PYTHON_DIR ${CMAKE_INSTALL_DATADIR}/bmdebug CACHE STRING "Where to install bmdebug.py, such as Python's site-packages")
install(TARGETS bmdebug bmdebug-cli RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES python/bmdebug.py DESTINATION ${BMDEBUG_PYTHON_DIR})
install(FILES target/bmd_stream.h DESTINATION ${CMAKE_INSTALL_DATADIR}/bmdebug/target)
install(FILES README.md LICENSE.md DESTINATION ${CMAKE_INSTALL_DOCDIR})
install(DIRECTORY docs DESTINATION ${CMAKE_INSTALL_DOCDIR})
if(UNIX AND NOT APPLE)
    foreach(size 16 24 32 48 64 128 256)
        install(FILES app/icon/${size}.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/${size}x${size}/apps RENAME bmdebug.png)
    endforeach()
    install(FILES app/icon/bmdebug.svg DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps)
    install(FILES packaging/linux/bmdebug.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
    install(FILES packaging/linux/bmdebug.xml DESTINATION ${CMAKE_INSTALL_DATADIR}/mime/packages)
    install(FILES packaging/linux/70-bmdebug.rules DESTINATION lib/udev/rules.d) # never lib64
endif()

option(BUILD_TESTING "Build the tests" ON)
if(NOT BUILD_TESTING)
    return()
endif()
find_package(Qt6 REQUIRED COMPONENTS Test)
enable_testing()
add_executable(unit_test tests/unit_test.cpp)
target_link_libraries(unit_test PRIVATE gui Qt6::Test)
target_compile_definitions(unit_test PRIVATE TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
if(WIN32) # where Qt does not write to the output that ctest shows
    add_test(NAME unit COMMAND unit_test -o ${CMAKE_CURRENT_BINARY_DIR}/unit_test.txt,txt)
else()
    add_test(NAME unit COMMAND unit_test)
endif()
add_executable(widget_test tests/widget_test.cpp)
target_link_libraries(widget_test PRIVATE gui Qt6::Test)
add_test(NAME widget COMMAND widget_test)
add_executable(paths_test tests/paths_test.cpp)
target_link_libraries(paths_test PRIVATE gui Qt6::Test)
target_compile_definitions(paths_test PRIVATE TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
add_test(NAME paths COMMAND paths_test ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(paths PROPERTIES SKIP_RETURN_CODE 77 ENVIRONMENT QT_QPA_PLATFORM=offscreen)
add_executable(jlink_test tests/jlink_test.cpp tests/fake_jlink.cpp)
target_link_libraries(jlink_test PRIVATE probe PkgConfig::LIBUSB ${CMAKE_DL_LIBS})
add_test(NAME jlink COMMAND jlink_test)
add_executable(choice_test tests/choice_test.cpp tests/fake_jlink.cpp)
target_link_libraries(choice_test PRIVATE gui Qt6::Test PkgConfig::LIBUSB ${CMAKE_DL_LIBS})
target_compile_definitions(choice_test PRIVATE TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
add_test(NAME choice COMMAND choice_test)
set_tests_properties(choice PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
add_executable(project_test tests/project_test.cpp)
target_link_libraries(project_test PRIVATE gui Qt6::Test)
target_compile_definitions(project_test PRIVATE TEST_DATA="${CMAKE_CURRENT_SOURCE_DIR}/tests/data" $<$<BOOL:${KF6SyntaxHighlighting_FOUND}>:HAVE_SYNTAX_HIGHLIGHTING>)
add_test(NAME project COMMAND project_test ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(project PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)
add_executable(script_target tests/script_target.cpp)
target_link_libraries(script_target PRIVATE probe)
add_executable(script_window tests/script_window.cpp)
target_link_libraries(script_window PRIVATE gui)
find_package(Python3 3.9 COMPONENTS Interpreter QUIET)
if(Python3_FOUND AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME script COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/script_test.py $<TARGET_FILE:script_target> $<TARGET_FILE:script_window>)
    set_tests_properties(script PROPERTIES ENVIRONMENT "BMDEBUG_CLI=$<TARGET_FILE:bmdebug-cli>;PYTHONDONTWRITEBYTECODE=1;QT_QPA_PLATFORM=offscreen" TIMEOUT 300)
endif()
set_tests_properties(paths jlink choice project PROPERTIES TIMEOUT 300)
# Needs the board running the PoC program, so it is not registered with ctest.
add_executable(swo_test tests/swo_test.cpp)
target_link_libraries(swo_test PRIVATE probe)
add_executable(swo_window_test tests/swo_window_test.cpp)
target_link_libraries(swo_window_test PRIVATE gui Qt6::Test)
add_executable(board_test tests/board_test.cpp)
target_link_libraries(board_test PRIVATE gui Qt6::Test)
# The same checks over each kind of connection. Also needs the board.
add_executable(link_test tests/link_test.cpp tests/fake_jlink.cpp)
target_link_libraries(link_test PRIVATE probe PkgConfig::LIBUSB ${CMAKE_DL_LIBS})
# The source debugger. Needs the board, and an ARM GDB.
add_executable(debug_test tests/debug_test.cpp)
target_link_libraries(debug_test PRIVATE gui Qt6::Test)
add_executable(riscv_window_test tests/riscv_window_test.cpp)
target_link_libraries(riscv_window_test PRIVATE gui Qt6::Test)
add_executable(riscv_rtos_test tests/riscv_rtos_test.cpp)
target_link_libraries(riscv_rtos_test PRIVATE gui Qt6::Test)
add_executable(change_test tests/change_test.cpp)
target_link_libraries(change_test PRIVATE gui Qt6::Test)
add_executable(esp_lp_test tests/esp_lp_test.cpp)
target_link_libraries(esp_lp_test PRIVATE gui Qt6::Test)
add_executable(esp_window_test tests/esp_window_test.cpp)
target_link_libraries(esp_window_test PRIVATE gui Qt6::Test)
# Values in the variable tree and the watch list. Needs the board.
add_executable(value_test tests/value_test.cpp)
target_link_libraries(value_test PRIVATE gui Qt6::Test)
# Somebody's own GDB, with threads and flash. Needs the board, and an ARM GDB.
add_executable(serve_test tests/serve_test.cpp)
target_link_libraries(serve_test PRIVATE gui Qt6::Test)
# The tasks of an RTOS. Needs the board running poc/rtos.
add_executable(rtos_test tests/rtos_test.cpp)
target_link_libraries(rtos_test PRIVATE gui Qt6::Test)
# The second core of a chip. Needs the board running poc/cores, and overwrites the start of its flash.
add_executable(core_test tests/core_test.cpp)
target_link_libraries(core_test PRIVATE gui Qt6::Test)
# Two cores with a debug port each. Needs an RP2040, and loads poc/rp2040 into its RAM.
add_executable(rp2040_test tests/rp2040_test.cpp)
target_link_libraries(rp2040_test PRIVATE probe)
add_executable(riscv_test tests/riscv_test.cpp)
target_link_libraries(riscv_test PRIVATE probe)
add_executable(esp_flash_test tests/esp_flash_test.cpp)
target_link_libraries(esp_flash_test PRIVATE probe)
# The breakpoints window. Needs the board running the PoC program, and an ARM GDB.
add_executable(break_test tests/break_test.cpp)
target_link_libraries(break_test PRIVATE gui Qt6::Test)
# What faults look like. Needs the board, and loads poc/faults into its RAM.
add_executable(fault_test tests/fault_test.cpp)
target_link_libraries(fault_test PRIVATE gui Qt6::Test)
# Programming. Needs the board and its CMSIS pack, and overwrites the start of its flash.
add_executable(flash_test tests/flash_test.cpp)
target_link_libraries(flash_test PRIVATE gui Qt6::Test)
# The same through another GDB server, which has to run already.
add_executable(server_flash_test tests/server_flash_test.cpp)
target_link_libraries(server_flash_test PRIVATE gui Qt6::Test)
# Memory, disassembly and CPU registers. Needs the board running the PoC program, and an ARM GDB.
add_executable(machine_test tests/machine_test.cpp)
target_link_libraries(machine_test PRIVATE gui Qt6::Test)
# Text through RTT. Needs the board running the PoC program.
add_executable(terminal_test tests/terminal_test.cpp)
target_link_libraries(terminal_test PRIVATE gui Qt6::Test)
# Events that the firmware records. Needs the board running poc/events.
add_executable(event_test tests/event_test.cpp)
target_link_libraries(event_test PRIVATE gui Qt6::Test)
# Plots of expressions. Needs the board running the PoC program.
add_executable(expression_test tests/expression_test.cpp)
target_link_libraries(expression_test PRIVATE gui Qt6::Test)
# What the bandwidth goes to. Needs the board running the PoC program.
add_executable(interrupt_test tests/interrupt_test.cpp)
target_link_libraries(interrupt_test PRIVATE gui Qt6::Test)
add_executable(traffic_test tests/traffic_test.cpp)
target_link_libraries(traffic_test PRIVATE gui Qt6::Test)
# Which functions take the time. Needs the board running the PoC program.
add_executable(profile_test tests/profile_test.cpp)
target_link_libraries(profile_test PRIVATE gui Qt6::Test)
# Snapshots. Needs the board, and an ARM GDB, and loads programs into its RAM.
add_executable(snapshot_test tests/snapshot_test.cpp)
target_link_libraries(snapshot_test PRIVATE gui Qt6::Test)
# The chip's registers. Needs the board running the PoC program, and its CMSIS pack.
add_executable(register_test tests/register_test.cpp)
target_link_libraries(register_test PRIVATE gui Qt6::Test)
# A bootloader and an application together, with crashes. Needs the board and its CMSIS pack,
# and overwrites the start of its flash with poc/boot.
add_executable(stages_test tests/stages_test.cpp)
target_link_libraries(stages_test PRIVATE gui Qt6::Test)
