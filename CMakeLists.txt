# tinydesk host build: the core, the demo apps, a desktop port (POSIX or
# Windows console), unit tests and examples.
#
#   cmake -B build && cmake --build build && ./build/tinydesk
#   ctest --test-dir build --output-on-failure
#
# The ESP32 firmware is built by separate ESP-IDF projects: ports/esp32c6,
# ports/esp32, ports/esp32-4mb and ports/esp32s3, with their shared code in
# ports/esp_idf.
cmake_minimum_required(VERSION 3.16)
project(tinydesk C)

# On a PC the file root is <working directory>/tinydesk_fs: allow long paths.
add_compile_definitions(TD_PATH_MAX=512)

option(TD_WITH_TDSH "Embed TinyDesk Shell in the Terminal app" ON)
option(TD_WITH_PYTHON "Add MicroPython to TinyDesk Shell (the py command)" ON)
option(TD_BUILD_TESTS "Build unit tests" ON)
option(TD_BUILD_EXAMPLES "Build examples" ON)
option(TD_RENDER_OPTIMIZE "Optimize native rendering hot paths" ON)
if(TD_RENDER_OPTIMIZE AND CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set_source_files_properties(apps/pyui.c apps/pyui_cache.c src/picture.c
        src/canvas.c src/screen.c src/render.c src/wm.c
        tools/sim_lcd.c tests/test_crowpanel_display.c PROPERTIES COMPILE_OPTIONS "-O2")
endif()

set(TDSH_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/third_party/tdsh)

if(MSVC)
    set(TD_WARNINGS /W4 /WX /utf-8)   # sources contain UTF-8 icon glyphs
else()
    set(TD_WARNINGS -Wall -Wextra -Wpedantic -Werror)
endif()

# ---------------------------------------------------------------- core
add_library(tinydesk_core STATIC
    src/canvas.c
    src/picture.c
    src/font.c
    src/draw.c
    src/event.c
    src/input.c
    src/render.c
    src/screen.c
    src/td.c
    src/theme.c
    src/timer.c
    src/utf8.c
    src/vterm.c
    src/widgets.c
    src/wm.c
)
target_include_directories(tinydesk_core PUBLIC include)
target_compile_definitions(tinydesk_core PUBLIC TD_PICTURE_MAX=128)
set_target_properties(tinydesk_core PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_compile_options(tinydesk_core PRIVATE ${TD_WARNINGS})

# ------------------------------------------------ protocols (MQTT, Modbus)
add_library(tinydesk_proto STATIC
    proto/td_modbus.c
    proto/td_mqtt.c
    proto/td_mqtt_conf.c
    proto/td_sock.c
    proto/td_tls.c
)
target_include_directories(tinydesk_proto PUBLIC proto)
set_target_properties(tinydesk_proto PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_compile_options(tinydesk_proto PRIVATE ${TD_WARNINGS})
if(WIN32)
    target_link_libraries(tinydesk_proto PUBLIC ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(tinydesk_proto PUBLIC Threads::Threads)
endif()

# MQTT over TLS needs mbedTLS 3.x. Point TD_MBEDTLS_DIR at its source tree,
# or leave it empty to use ESP-IDF's copy when one is installed. Without it
# the host build still works, only mqtts is refused.
set(TD_MBEDTLS_DIR "" CACHE PATH "mbedTLS 3.x source tree (for MQTT over TLS)")
# Release builds set this, so a program without TLS is never published.
option(TD_REQUIRE_TLS "Stop when no mbedTLS source tree is found" OFF)
if(NOT TD_MBEDTLS_DIR)
    foreach(cand "$ENV{IDF_PATH}/components/mbedtls/mbedtls"
                 "C:/Espressif/frameworks/esp-idf-v5.3.1/components/mbedtls/mbedtls"
                 "/mnt/c/Espressif/frameworks/esp-idf-v5.3.1/components/mbedtls/mbedtls"
                 "$ENV{HOME}/esp/esp-idf/components/mbedtls/mbedtls")
        if(EXISTS "${cand}/include/mbedtls/ssl.h")
            set(TD_MBEDTLS_DIR "${cand}")
            break()
        endif()
    endforeach()
endif()
if(TD_MBEDTLS_DIR)
    message(STATUS "tinydesk: MQTT over TLS with mbedTLS from ${TD_MBEDTLS_DIR}")
    set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(GEN_FILES OFF CACHE BOOL "" FORCE)
    add_subdirectory(${TD_MBEDTLS_DIR} ${CMAKE_BINARY_DIR}/mbedtls EXCLUDE_FROM_ALL)
    target_link_libraries(tinydesk_proto PUBLIC mbedtls mbedx509 mbedcrypto)
    target_compile_definitions(tinydesk_proto PUBLIC TD_HAVE_TLS)
    if(WIN32)
        target_link_libraries(tinydesk_proto PUBLIC crypt32 bcrypt)
    endif()
elseif(TD_REQUIRE_TLS)
    message(FATAL_ERROR "tinydesk: TD_REQUIRE_TLS is set but no mbedTLS source tree was found; "
                        "set TD_MBEDTLS_DIR (for example a checkout of https://github.com/Mbed-TLS/mbedtls, v3.6.x)")
else()
    message(STATUS "tinydesk: no mbedTLS found, MQTT over TLS disabled")
endif()

# ---------------------------------------------------------------- apps
add_library(tinydesk_apps STATIC
    apps/about.c
    apps/imu.c
    apps/apps.c
    apps/counter.c
    apps/pixels.c
    apps/imagefile.c
    apps/imageview.c
    apps/mouse.c
    apps/keyboard.c
    apps/datetime.c
    apps/desktop.c
    apps/editor.c
    apps/editor_py.c
    apps/files.c
    apps/logview.c
    apps/modbus.c
    apps/mqtt.c
    apps/network.c
    apps/gps.c
    apps/usbset.c
    apps/bluetooth.c
    apps/displays.c
    apps/pyui.c
    apps/pyui_cache.c
    apps/pyui_font.c
    apps/trash.c
    apps/search.c
    apps/kiosk.c
    apps/session.c
    apps/login.c
    apps/users.c
    apps/osk.c
    apps/store.c
    apps/remote.c
    apps/shortcut.c
    apps/settings.c
    apps/sysmon.c
    apps/taskmgr.c
    apps/terminal.c
    apps/update.c
)
target_include_directories(tinydesk_apps PUBLIC apps)
# Python canvases may cover a whole large terminal several times (pages), and
# have pixels and images, as with PSRAM on a board.
set(TD_HOST_PYUI_MAX_CELLS 32000 CACHE STRING "Host canvas cells (2000 to exercise small-board limits)")
set(TD_HOST_PYUI_MAX_PIXELS 2097152 CACHE STRING "Host pixel bytes (16384 to exercise small-board limits)")
target_compile_definitions(tinydesk_apps PUBLIC TD_PYUI_MAX_CELLS=${TD_HOST_PYUI_MAX_CELLS} TD_PYUI_MAX_PIXELS=${TD_HOST_PYUI_MAX_PIXELS})
target_link_libraries(tinydesk_apps PUBLIC tinydesk_core tinydesk_proto)
set_target_properties(tinydesk_apps PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON C_EXTENSIONS OFF)
target_compile_options(tinydesk_apps PRIVATE ${TD_WARNINGS})

# ------------------------------------------------------------ host HAL
if(WIN32)
    add_library(tinydesk_hal STATIC ports/windows/hal_win.c)
else()
    add_library(tinydesk_hal STATIC ports/posix/hal_posix.c)
endif()
target_include_directories(tinydesk_hal PUBLIC ports/common)
target_link_libraries(tinydesk_hal PUBLIC tinydesk_core)
set_target_properties(tinydesk_hal PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
target_compile_options(tinydesk_hal PRIVATE ${TD_WARNINGS})

# -------------------------------------------------------------- TinyDesk Shell
if(TD_WITH_TDSH)
    set(TDSH_CORE_SRCS
        ${TDSH_ROOT}/src/core/tdsh_builtin.c
        ${TDSH_ROOT}/src/core/tdsh_venv.c
        ${TDSH_ROOT}/src/core/tdsh_core.c
        ${TDSH_ROOT}/src/core/tdsh_parser.c
        ${TDSH_ROOT}/src/core/tdsh_path.c
        ${TDSH_ROOT}/src/core/tdsh_script.c
        ${TDSH_ROOT}/src/core/tdsh_terminal.c
        ${TDSH_ROOT}/src/core/tdsh_board.c
    )
    if(WIN32)
        # The TinyDesk Shell core expects newlib/glibc stdio; the compat layer adds
        # per-thread stdin/stdout and funopen() on the Windows C runtime.
        # (TinyDesk Shell's Windows port, ports/windows in the submodule.)
        set(TDSH_WIN_DIR ${TDSH_ROOT}/ports/windows)
        # The compat layer itself must see the real C-runtime stdio, so it is
        # built separately, without the forced include.
        add_library(tdsh_wincompat STATIC ${TDSH_WIN_DIR}/tdsh_win_compat.c)
        target_include_directories(tdsh_wincompat PUBLIC ${TDSH_WIN_DIR})
        add_library(tdsh STATIC
            ${TDSH_CORE_SRCS}
            ${TDSH_WIN_DIR}/tdsh_platform_win.c
            ${TDSH_WIN_DIR}/tdsh_win_commands.c
        )
        target_include_directories(tdsh PUBLIC ${TDSH_ROOT}/include ${TDSH_WIN_DIR})
        # ifconfig and ping use the IP Helper API.
        target_link_libraries(tdsh PUBLIC tdsh_wincompat iphlpapi ws2_32)
        set(TDSH_COMPAT_FLAG -include ${TDSH_WIN_DIR}/tdsh_win_compat.h)
        target_compile_options(tdsh PRIVATE ${TDSH_COMPAT_FLAG})
    else()
        find_package(Threads REQUIRED)
        add_library(tdsh STATIC
            ${TDSH_CORE_SRCS}
            ${TDSH_ROOT}/ports/posix/tdsh_posix.c
            ${TDSH_ROOT}/ports/posix/tdsh_posix_commands.c
            ${TDSH_ROOT}/ports/posix/tdsh_nano_posix.c
        )
        target_include_directories(tdsh PUBLIC ${TDSH_ROOT}/include ${TDSH_ROOT}/ports/posix)
        target_link_libraries(tdsh PUBLIC Threads::Threads)
    endif()
    # Third-party code: built as GNU C11, without tinydesk's -Werror.
    set_target_properties(tdsh PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
    target_compile_options(tdsh PRIVATE -w)
endif()

# ------------------------------------------------- MicroPython (py)
# MicroPython from TinyDesk Shell (third_party/tdsh/python: the
# interpreter, the py command, machine), with TinyDesk's own modules
# (tinydesk, _tdui; tdui and tdapp frozen) and the tables generated for
# both in ports/common/python/gen (tools/micropython/gen.sh).
if(TD_WITH_TDSH AND TD_WITH_PYTHON)
    include(${TDSH_ROOT}/python/tdsh_python.cmake)
    tdsh_add_python(NAME td_python
        GEN_DIR ${CMAKE_CURRENT_SOURCE_DIR}/ports/common/python/gen
        EXTRA_SRCS ${CMAKE_CURRENT_SOURCE_DIR}/ports/common/python/td_py_mod.c
                   ${CMAKE_CURRENT_SOURCE_DIR}/ports/common/python/td_py_tdui.c
        LINK tdsh tinydesk_apps
        COMPAT_FLAG ${TDSH_COMPAT_FLAG}
        BOARD_NAME TinyDesk
        HELP_EXTERNAL)   # td_py_mod.c's help() text
    target_include_directories(td_python PUBLIC ports/common/python)
    if(TD_MBEDTLS_DIR)
        # ssl, and hashlib's sha1 and md5, come from mbedTLS (sha256 without it too)
        target_compile_definitions(td_python PRIVATE TD_PY_MBEDTLS)
        target_link_libraries(td_python PRIVATE mbedtls mbedx509 mbedcrypto)
    endif()
endif()

# ---------------------------------------------------------- executable
# Downloads (ports/common/host_fetch.c) run in a thread.
find_package(Threads REQUIRED)
add_executable(tinydesk
    ports/common/host_main.c
    ports/common/td_fs_stdio.c
    ports/common/host_fetch.c
    $<IF:$<BOOL:${WIN32}>,ports/windows/main.c,ports/posix/main.c>
)
target_link_libraries(tinydesk PRIVATE tinydesk_apps tinydesk_hal Threads::Threads)
set_target_properties(tinydesk PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_compile_options(tinydesk PRIVATE ${TD_WARNINGS})
if(TD_WITH_TDSH)
    target_sources(tinydesk PRIVATE ports/common/tdsh_bridge_host.c ports/common/td_proto_cmds.c)
    target_compile_definitions(tinydesk PRIVATE TD_WITH_TDSH)
    target_link_libraries(tinydesk PRIVATE tdsh)
    if(TD_WITH_PYTHON)
        target_link_libraries(tinydesk PRIVATE td_python)
    endif()
    if(WIN32)
        # The bridge assigns stdin/stdout for the shell thread, and the
        # commands print through the shell thread's stdout.
        set_source_files_properties(ports/common/tdsh_bridge_host.c ports/common/td_proto_cmds.c PROPERTIES
            COMPILE_OPTIONS "${TDSH_COMPAT_FLAG}")
    endif()
endif()

# Simulated terminal for end-to-end checks (see tools/tdsim.c).
add_executable(tdsim
    tools/tdsim.c
    tools/net_fake.c
    ports/common/host_main.c
    ports/common/td_fs_stdio.c
    ports/common/host_fetch.c
)
target_link_libraries(tdsim PRIVATE tinydesk_apps tinydesk_hal Threads::Threads)
set_target_properties(tdsim PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
target_compile_options(tdsim PRIVATE ${TD_WARNINGS})
if(TD_WITH_TDSH)
    target_sources(tdsim PRIVATE ports/common/tdsh_bridge_host.c ports/common/td_proto_cmds.c)
    target_compile_definitions(tdsim PRIVATE TD_WITH_TDSH)
    target_link_libraries(tdsim PRIVATE tdsh)
    if(TD_WITH_PYTHON)
        target_link_libraries(tdsim PRIVATE td_python)
    endif()
endif()

# Render a raw capture from real hardware (see tools/serial_probe.py).
if(TD_BUILD_TESTS)
    add_executable(tdsim_lcd tools/tdsim.c tools/sim_lcd.c tools/net_fake.c
        ports/common/host_main.c ports/common/td_fs_stdio.c ports/common/host_fetch.c
        ports/crowpanel7/main/font8x16.c ports/crowpanel7/main/font10x20.c
        ports/crowpanel7/main/font12x24.c ports/crowpanel7/main/font16x32.c)
    target_include_directories(tdsim_lcd PRIVATE tests)
    target_compile_definitions(tdsim_lcd PRIVATE TD_SIM_LCD)
    target_link_libraries(tdsim_lcd PRIVATE tinydesk_apps tinydesk_hal Threads::Threads)
    set_target_properties(tdsim_lcd PROPERTIES C_STANDARD 11 C_EXTENSIONS ON)
    target_compile_options(tdsim_lcd PRIVATE ${TD_WARNINGS})
    if(TD_WITH_TDSH)
        target_sources(tdsim_lcd PRIVATE ports/common/tdsh_bridge_host.c ports/common/td_proto_cmds.c)
        target_compile_definitions(tdsim_lcd PRIVATE TD_WITH_TDSH)
        target_link_libraries(tdsim_lcd PRIVATE tdsh)
        if(TD_WITH_PYTHON)
            target_link_libraries(tdsim_lcd PRIVATE td_python)
        endif()
    endif()
endif()

add_executable(vtshot tools/vtshot.c)
target_link_libraries(vtshot PRIVATE tinydesk_core)
set_target_properties(vtshot PROPERTIES C_STANDARD 11)
target_compile_options(vtshot PRIVATE ${TD_WARNINGS})

# ------------------------------------------------------------ examples
if(TD_BUILD_EXAMPLES)
    foreach(ex hello_window counter_app)
        add_executable(${ex} examples/${ex}.c)
        target_link_libraries(${ex} PRIVATE tinydesk_core tinydesk_hal)
        set_target_properties(${ex} PROPERTIES C_STANDARD 11)
        target_compile_options(${ex} PRIVATE ${TD_WARNINGS})
    endforeach()
endif()

# --------------------------------------------------------------- tests
if(TD_BUILD_TESTS)
    enable_testing()
    add_executable(test_console_access ${TDSH_ROOT}/tests/test_console_access.c)
    target_include_directories(test_console_access PRIVATE ${TDSH_ROOT}/include)
    set_target_properties(test_console_access PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_console_access PRIVATE ${TD_WARNINGS})
    add_test(NAME test_console_access COMMAND test_console_access)
    add_executable(test_permissions ${TDSH_ROOT}/tests/test_permissions.c)
    target_link_libraries(test_permissions PRIVATE tdsh)
    add_test(NAME test_permissions COMMAND test_permissions)
    if(TARGET mbedcrypto AND NOT MSVC)
        add_executable(test_users_storage ${TDSH_ROOT}/tests/test_users_storage.c)
        target_include_directories(test_users_storage PRIVATE ${TDSH_ROOT}/tests/users_stubs)
        target_link_libraries(test_users_storage PRIVATE tdsh mbedcrypto)
        target_compile_options(test_users_storage PRIVATE -Wall -Wextra -Werror)
        add_test(NAME test_users_storage COMMAND test_users_storage)
    endif()
    foreach(t test_utf8 test_input test_render test_vterm test_wm test_select test_widgets test_canvas test_link test_font)
        add_executable(${t} tests/${t}.c)
        target_link_libraries(${t} PRIVATE tinydesk_core)
        set_target_properties(${t} PROPERTIES C_STANDARD 11)
        target_compile_options(${t} PRIVATE ${TD_WARNINGS})
        add_test(NAME ${t} COMMAND ${t})
    endforeach()
    add_executable(test_proto tests/test_proto.c)
    target_link_libraries(test_proto PRIVATE tinydesk_proto)
    set_target_properties(test_proto PROPERTIES C_STANDARD 11)
    target_compile_options(test_proto PRIVATE ${TD_WARNINGS})
    add_test(NAME test_proto COMMAND test_proto)
    # The tdui contract file (for app makers) against the C and Python code.
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(Python3_Interpreter_FOUND)
        add_test(NAME tdui_contract COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_tdui_contract.py)
        # The public C API against api/tinydesk.api (the shell's tools/check_api.py;
        # see STABILITY.md). Record a meant change with --record.
        file(GLOB TD_PUBLIC_HEADERS ${CMAKE_CURRENT_SOURCE_DIR}/include/tinydesk/*.h)
        list(APPEND TD_PUBLIC_HEADERS
             ${CMAKE_CURRENT_SOURCE_DIR}/apps/td_apps.h
             ${CMAKE_CURRENT_SOURCE_DIR}/proto/td_modbus.h ${CMAKE_CURRENT_SOURCE_DIR}/proto/td_mqtt.h
             ${CMAKE_CURRENT_SOURCE_DIR}/proto/td_sock.h ${CMAKE_CURRENT_SOURCE_DIR}/proto/td_tls.h
             ${CMAKE_CURRENT_SOURCE_DIR}/ports/common/td_fs_stdio.h ${CMAKE_CURRENT_SOURCE_DIR}/ports/common/td_host_hal.h
             ${CMAKE_CURRENT_SOURCE_DIR}/ports/common/python/td_py_desktop.h)
        add_test(NAME api_stable COMMAND Python3::Interpreter ${TDSH_ROOT}/tools/check_api.py
                 ${CMAKE_CURRENT_SOURCE_DIR}/api/tinydesk.api ${TD_PUBLIC_HEADERS})
        # The board.conf keys TinyDesk reads against api/board_keys.txt.
        add_test(NAME board_keys COMMAND Python3::Interpreter ${TDSH_ROOT}/tools/check_board_keys.py
                 api/board_keys.txt apps ports proto src
                 WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
        # The tdui frozen into the firmware is tdui.py (run in the simulator).
        if(TD_WITH_TDSH AND TD_WITH_PYTHON)
            add_test(NAME tdui_frozen COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_tdui_frozen.py
                     $<TARGET_FILE:tdsim>)
            # The app library (tdapp) works there: pages, links, bindings.
            add_test(NAME tdapp_works COMMAND Python3::Interpreter ${CMAKE_CURRENT_SOURCE_DIR}/tools/check_tdapp.py
                     $<TARGET_FILE:tdsim>)
        endif()
    endif()
    add_executable(test_editor tests/test_editor.c)
    target_link_libraries(test_editor PRIVATE tinydesk_apps)
    set_target_properties(test_editor PROPERTIES C_STANDARD 11)
    target_compile_options(test_editor PRIVATE ${TD_WARNINGS})
    add_test(NAME test_editor COMMAND test_editor)
    add_executable(test_columns tests/test_columns.c)
    target_link_libraries(test_columns PRIVATE tinydesk_apps)
    set_target_properties(test_columns PROPERTIES C_STANDARD 11)
    target_compile_options(test_columns PRIVATE ${TD_WARNINGS})
    add_test(NAME test_columns COMMAND test_columns)
    if(TD_WITH_TDSH AND TD_WITH_PYTHON)
        add_executable(test_py_pins tests/test_py_pins.c ${TDSH_ROOT}/python/hw/td_py_hw_pins.c)
        target_include_directories(test_py_pins PRIVATE ${TDSH_ROOT}/python/hw)
        target_link_libraries(test_py_pins PRIVATE tdsh)
        set_target_properties(test_py_pins PROPERTIES C_STANDARD 11)
        target_compile_options(test_py_pins PRIVATE ${TD_WARNINGS})
        add_test(NAME test_py_pins COMMAND test_py_pins)
        # The same rules on a board whose desktop link is USB, not UART0 (the
        # Nano ESP32, TD_LINK_USJ; from PR #15).
        add_executable(test_py_pins_usj tests/test_py_pins.c ${TDSH_ROOT}/python/hw/td_py_hw_pins.c)
        target_include_directories(test_py_pins_usj PRIVATE ${TDSH_ROOT}/python/hw)
        target_link_libraries(test_py_pins_usj PRIVATE tdsh)
        set_target_properties(test_py_pins_usj PROPERTIES C_STANDARD 11)
        target_compile_options(test_py_pins_usj PRIVATE ${TD_WARNINGS})
        target_compile_definitions(test_py_pins_usj PRIVATE TD_LINK_USJ TD_EXPECT_USJ)
        add_test(NAME test_py_pins_usj COMMAND test_py_pins_usj)
    endif()
    add_executable(test_desktop tests/test_desktop.c)
    target_link_libraries(test_desktop PRIVATE tinydesk_apps)
    set_target_properties(test_desktop PROPERTIES C_STANDARD 11)
    target_compile_options(test_desktop PRIVATE ${TD_WARNINGS})
    add_test(NAME test_desktop COMMAND test_desktop)
    # The T-Watch Ultra's glass margins: geometry, hit test and the coordinate
    # spaces between them. Pure arithmetic, so it needs no hardware -- which is
    # the point, because the three faults it was written for were all found on
    # the glass and all three were arithmetic.
    # font8x16.c is here so the label test can ask whether the font really has
    # the degree sign, rather than assuming a code point the table might not
    # carry. The table is generated and portable, so this costs nothing.
    add_executable(test_twatch_edges tests/test_twatch_edges.c
                   ports/twatchultra/main/font8x16.c)
    target_include_directories(test_twatch_edges PRIVATE ports/twatchultra/main)
    set_target_properties(test_twatch_edges PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_twatch_edges PRIVATE ${TD_WARNINGS})
    add_test(NAME test_twatch_edges COMMAND test_twatch_edges)

    # The Tamagotchi's margin buttons, including the hold-to-arm interlock on
    # Save/Load/Reset. Pure arithmetic over a small set, so the orders a human
    # tester never tries -- arm pressed then released, then the destructive
    # button -- can be walked exhaustively at a desk.
    # The IMU posture words: a pure function of three floats that decides what a
    # person reads on the window, so it is swept here rather than by holding a
    # watch at an angle. Kept in its own file with no ESP-IDF dependencies for
    # exactly this reason.
    add_executable(test_imu_posture tests/test_imu_posture.c
                   ports/twatchultra/main/imu_posture.c)
    target_include_directories(test_imu_posture PRIVATE ports/twatchultra/main include tests)
    set_target_properties(test_imu_posture PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_imu_posture PRIVATE ${TD_WARNINGS})
    add_test(NAME test_imu_posture COMMAND test_imu_posture)

    # The on-flash pattern store: a serialiser with a CRC, so the corruption and
    # truncation branches can be walked exhaustively at a desk. A pattern that
    # decodes wrongly is written back into the engine and simply never matches,
    # which a wearer experiences as "it forgot" -- so every refusal is tested.
    add_executable(test_klio_store tests/test_klio_store.c
                   ports/twatchultra/main/klio_store.c)
    target_include_directories(test_klio_store PRIVATE ports/twatchultra/main include tests)
    set_target_properties(test_klio_store PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_klio_store PRIVATE ${TD_WARNINGS})
    add_test(NAME test_klio_store COMMAND test_klio_store)

    # THE SAME SUITE UNDER A SANITISER, because part of a decoder's contract is
    # not reading past the buffer it is handed, and an over-read is invisible to
    # a plain build: the test's own copy of the file sat in a static array wider
    # than the file, so a removed bounds check survived a clean run. The suite
    # allocates its decode buffers at exactly the file's length precisely so this
    # target can see a violation. Gated on the compiler supporting it, so a
    # toolchain without ASan simply does not build this one.
    include(CheckCCompilerFlag)
    # The probe must pass the flag to the LINK step as well, or it fails on
    # `__asan_init` being undefined -- a check that says "no ASan" on a
    # toolchain that has it, which is how this block first went quietly inert.
    set(CMAKE_REQUIRED_FLAGS "-fsanitize=address")
    set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=address")
    check_c_compiler_flag("-fsanitize=address" TD_HAVE_ASAN)
    unset(CMAKE_REQUIRED_FLAGS)
    unset(CMAKE_REQUIRED_LINK_OPTIONS)
    if(TD_HAVE_ASAN)
        add_executable(test_klio_store_asan tests/test_klio_store.c
                       ports/twatchultra/main/klio_store.c)
        target_include_directories(test_klio_store_asan PRIVATE
                       ports/twatchultra/main include tests)
        set_target_properties(test_klio_store_asan PROPERTIES
                       C_STANDARD 11 C_STANDARD_REQUIRED ON)
        target_compile_options(test_klio_store_asan PRIVATE ${TD_WARNINGS}
                       -fsanitize=address,undefined -fno-omit-frame-pointer -g)
        target_link_options(test_klio_store_asan PRIVATE -fsanitize=address,undefined)
        add_test(NAME test_klio_store_asan COMMAND test_klio_store_asan)
    endif()

    add_executable(test_tama_ui tests/test_tama_ui.c ports/twatchultra/main/tama_ui.c)
    target_include_directories(test_tama_ui PRIVATE ports/twatchultra/main)
    set_target_properties(test_tama_ui PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_tama_ui PRIVATE ${TD_WARNINGS})
    add_test(NAME test_tama_ui COMMAND test_tama_ui)

    # The pet's up time: the formatting arithmetic and the sidecar's 16 bytes.
    # Both are integer-division edges and a byte layout, which are exactly the
    # things that go wrong quietly -- a wrong age looks exactly like a right one.
    add_executable(test_tama_age tests/test_tama_age.c ports/twatchultra/main/tama_age.c)
    target_include_directories(test_tama_age PRIVATE ports/twatchultra/main)
    set_target_properties(test_tama_age PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_tama_age PRIVATE ${TD_WARNINGS})
    add_test(NAME test_tama_age COMMAND test_tama_age)

    # The map image's checksum, against vectors from zlib. If this disagrees with
    # tools/maps_tile.py every image is refused, and the symptom looks like a bad
    # card rather than like an arithmetic bug.
    add_executable(test_maps_crc tests/test_maps_crc.c)
    target_include_directories(test_maps_crc PRIVATE ports/twatchultra/main)
    set_target_properties(test_maps_crc PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_maps_crc PRIVATE ${TD_WARNINGS})
    add_test(NAME test_maps_crc COMMAND test_maps_crc)

    # The Music window's path line: how a 130-character directory becomes 38
    # cells. Every failure here looks like the browser being in the wrong
    # folder, so it is cheaper to test than to read off the glass.
    add_executable(test_music_pathline tests/test_music_pathline.c)
    target_include_directories(test_music_pathline PRIVATE ports/twatchultra/main)
    set_target_properties(test_music_pathline PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_music_pathline PRIVATE ${TD_WARNINGS})
    add_test(NAME test_music_pathline COMMAND test_music_pathline)

    # The Music window's row order: natural ordering, so "Disc 10" follows
    # "Disc 9" instead of "Disc 1".
    add_executable(test_music_order tests/test_music_order.c)
    target_include_directories(test_music_order PRIVATE ports/twatchultra/main)
    set_target_properties(test_music_order PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_music_order PRIVATE ${TD_WARNINGS})
    add_test(NAME test_music_order COMMAND test_music_order)

    # The gamepad decoder, against a real controller's descriptor and reports.
    # The file it tests needs ESP headers, so it is compiled with stub includes
    # that provide only what it references -- which is the point: if the decoder
    # grows a real ESP dependency, this build breaks first.
    add_executable(test_gamepad tests/test_gamepad.c
                   ports/esp_idf/app/hid_gamepad.c)
    target_include_directories(test_gamepad PRIVATE
                   ports/esp_idf/app tests tests/stub include)
    target_compile_definitions(test_gamepad PRIVATE
                   TD_HOST_TEST=1)
    set_target_properties(test_gamepad PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_gamepad PRIVATE ${TD_WARNINGS} -Wno-unused-parameter)
    add_test(NAME test_gamepad COMMAND test_gamepad)

    add_executable(test_trash tests/test_trash.c ports/common/td_fs_stdio.c)
    target_include_directories(test_trash PRIVATE ports/common)
    target_link_libraries(test_trash PRIVATE tinydesk_apps)
    set_target_properties(test_trash PROPERTIES C_STANDARD 11)
    target_compile_options(test_trash PRIVATE ${TD_WARNINGS})
    add_test(NAME test_trash COMMAND test_trash)
    add_executable(test_osk tests/test_osk.c)
    target_link_libraries(test_osk PRIVATE tinydesk_apps)
    set_target_properties(test_osk PROPERTIES C_STANDARD 11)
    target_compile_options(test_osk PRIVATE ${TD_WARNINGS})
    add_test(NAME test_osk COMMAND test_osk)
    add_executable(test_screens tests/test_screens.c)
    target_link_libraries(test_screens PRIVATE tinydesk_apps)
    set_target_properties(test_screens PROPERTIES C_STANDARD 11)
    target_compile_options(test_screens PRIVATE ${TD_WARNINGS})
    add_test(NAME test_screens COMMAND test_screens)
    add_executable(test_store tests/test_store.c)
    target_link_libraries(test_store PRIVATE tinydesk_apps)
    set_target_properties(test_store PROPERTIES C_STANDARD 11)
    target_compile_options(test_store PRIVATE ${TD_WARNINGS})
    add_test(NAME test_store COMMAND test_store)
    add_executable(test_pyui tests/test_pyui.c)
    target_link_libraries(test_pyui PRIVATE tinydesk_apps)
    set_target_properties(test_pyui PROPERTIES C_STANDARD 11)
    target_compile_options(test_pyui PRIVATE ${TD_WARNINGS})
    add_test(NAME test_pyui COMMAND test_pyui)
    # The Bluetooth window against a recording td_bt_ops_t.
    add_executable(test_bluetooth tests/test_bluetooth.c)
    target_link_libraries(test_bluetooth PRIVATE tinydesk_apps)
    set_target_properties(test_bluetooth PROPERTIES C_STANDARD 11)
    target_compile_options(test_bluetooth PRIVATE ${TD_WARNINGS})
    add_test(NAME test_bluetooth COMMAND test_bluetooth)
    add_executable(test_session tests/test_session.c)
    target_link_libraries(test_session PRIVATE tinydesk_apps)
    target_compile_options(test_session PRIVATE ${TD_WARNINGS})
    add_test(NAME test_session COMMAND test_session)
    add_executable(test_remembered_login tests/test_remembered_login.c)
    target_link_libraries(test_remembered_login PRIVATE tinydesk_apps)
    target_compile_options(test_remembered_login PRIVATE ${TD_WARNINGS})
    add_test(NAME test_remembered_login COMMAND test_remembered_login)
    add_test(NAME test_remembered_timeout COMMAND test_remembered_login timeout)
    add_executable(test_image tests/test_image.c ports/common/td_fs_stdio.c)
    target_include_directories(test_image PRIVATE ports/common)
    target_link_libraries(test_image PRIVATE tinydesk_apps)
    set_target_properties(test_image PROPERTIES C_STANDARD 11)
    target_compile_options(test_image PRIVATE ${TD_WARNINGS})
    add_test(NAME test_image COMMAND test_image)
    add_executable(test_native_apps tests/test_native_apps.c)
    target_link_libraries(test_native_apps PRIVATE tinydesk_apps)
    add_test(NAME test_native_apps COMMAND test_native_apps)
    # The IMU window's gesture section: five added rows that must not clip, and
    # a button/bar/status that must follow a pass through every state the port
    # can report -- including progress falling back to 0, which the engine does
    # on purpose and a UI must not paper over.
    add_executable(test_imu_app tests/test_imu_app.c)
    target_link_libraries(test_imu_app PRIVATE tinydesk_apps)
    set_target_properties(test_imu_app PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_compile_options(test_imu_app PRIVATE ${TD_WARNINGS})
    add_test(NAME test_imu_app COMMAND test_imu_app)
    add_executable(test_task_snapshot tests/test_task_snapshot.c)
    target_include_directories(test_task_snapshot PRIVATE tests)
    target_link_libraries(test_task_snapshot PRIVATE tinydesk_core)
    add_test(NAME test_task_snapshot COMMAND test_task_snapshot)
    add_executable(test_wav tests/test_wav.c)
    target_include_directories(test_wav PRIVATE tests)
    target_link_libraries(test_wav PRIVATE tinydesk_core)
    set_target_properties(test_wav PROPERTIES C_STANDARD 11)
    target_compile_options(test_wav PRIVATE ${TD_WARNINGS})
    add_test(NAME test_wav COMMAND test_wav)
    add_executable(test_music_duration tests/test_music_duration.c)
    target_include_directories(test_music_duration PRIVATE tests ports/twatchultra/main)
    target_link_libraries(test_music_duration PRIVATE tinydesk_core)
    set_target_properties(test_music_duration PROPERTIES C_STANDARD 11)
    target_compile_options(test_music_duration PRIVATE ${TD_WARNINGS})
    add_test(NAME test_music_duration COMMAND test_music_duration)
    # These two tests #include the port's .c file, so CMake does not otherwise
    # know that editing it should rebuild them -- ninja reports "no work to do"
    # and the test runs against the previous compile. That is the difference
    # between a test that checks the code and one that checks a memory of it,
    # and it was found by a negative control that silently did nothing.
    set_property(SOURCE tests/test_wav.c APPEND PROPERTY OBJECT_DEPENDS
                 ${CMAKE_CURRENT_SOURCE_DIR}/ports/twatchultra/main/wav.c)
    set_property(SOURCE tests/test_music_duration.c APPEND PROPERTY OBJECT_DEPENDS
                 ${CMAKE_CURRENT_SOURCE_DIR}/ports/twatchultra/main/music_duration.c
                 ${CMAKE_CURRENT_SOURCE_DIR}/ports/twatchultra/main/wav.c)
    set_property(SOURCE tests/test_ts_convert.c APPEND PROPERTY OBJECT_DEPENDS
                 ${CMAKE_CURRENT_SOURCE_DIR}/ports/twatchultra/main/ts_convert.c)
    add_executable(test_ts_convert tests/test_ts_convert.c)
    target_include_directories(test_ts_convert PRIVATE tests)
    target_link_libraries(test_ts_convert PRIVATE tinydesk_core)
    set_target_properties(test_ts_convert PROPERTIES C_STANDARD 11)
    target_compile_options(test_ts_convert PRIVATE ${TD_WARNINGS})
    add_test(NAME test_ts_convert COMMAND test_ts_convert)
    # Same include-the-source trick, and the same OBJECT_DEPENDS reason.
    set_property(SOURCE tests/test_nmea.c APPEND PROPERTY OBJECT_DEPENDS
                 ${CMAKE_CURRENT_SOURCE_DIR}/ports/twatchultra/main/nmea.c)
    add_executable(test_nmea tests/test_nmea.c)
    target_include_directories(test_nmea PRIVATE tests)
    target_link_libraries(test_nmea PRIVATE tinydesk_core)
    set_target_properties(test_nmea PROPERTIES C_STANDARD 11)
    target_compile_options(test_nmea PRIVATE ${TD_WARNINGS})
    add_test(NAME test_nmea COMMAND test_nmea)
    add_executable(test_crowpanel_display tests/test_crowpanel_display.c)
    target_include_directories(test_crowpanel_display PRIVATE tests)
    target_link_libraries(test_crowpanel_display PRIVATE tinydesk_core)
    set_target_properties(test_crowpanel_display PROPERTIES C_STANDARD 11)
    target_compile_options(test_crowpanel_display PRIVATE ${TD_WARNINGS})
    add_test(NAME test_crowpanel_display COMMAND test_crowpanel_display)
    add_executable(test_pyui_cache tests/test_pyui_cache.c apps/pyui_cache.c)
    target_include_directories(test_pyui_cache PRIVATE tests apps)
    set_target_properties(test_pyui_cache PROPERTIES C_STANDARD 11)
    target_compile_options(test_pyui_cache PRIVATE ${TD_WARNINGS})
    add_test(NAME test_pyui_cache COMMAND test_pyui_cache)
endif()
