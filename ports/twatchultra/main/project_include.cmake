# Build-wide compile definitions for this port.
#
# This file exists because of where the definition has to land, not what it
# does. `TD_SIZE_POLL_MS` is consulted in `src/td.c`, which belongs to the
# `tinydesk` component and is shared with every other port, so it must not be
# changed there. A definition set on this port's own component
# (`main/CMakeLists.txt`) reaches `main/` only, and `add_compile_definitions`
# in the top-level CMakeLists comes too late: ESP-IDF has already registered
# and configured the components by the time `project()` returns, so only the
# components added afterwards (the port's own `main`) inherit that directory
# scope. The `tinydesk` component is not one of them.
#
# ESP-IDF includes every component's `project_include.cmake` before that
# happens (tools/cmake/build.cmake, __build_process_project_includes), and a
# property set on the build there is applied to all components. So the
# definition has to be set from a project include, and this is the one
# belonging to the port's `main` component.
#
# TD_SIZE_POLL_MS=0 stops the desktop asking the terminal for its size once a
# second. The question exists because a serial terminal cannot report a
# resize; this panel's grid is fixed at build time, so there is nothing to
# discover. It is not free either: the query parks the cursor in the
# bottom-right corner to measure the terminal, and the cells it touches are
# marked changed, so the frame's dirty span reached from the top of the screen
# to the bottom and repainted the whole panel once a second -- on the glass
# and on the USB mirror.
idf_build_set_property(COMPILE_DEFINITIONS "TD_SIZE_POLL_MS=0" APPEND)

# --- No reconnect-on-silence resync.
#
# THE SAME KIND OF FAULT AS THE SIZE POLL ABOVE, and the same file is where it
# has to be fixed: `TD_RECONNECT_SILENCE_MS` is consulted in `src/td.c`, which
# belongs to the shared `tinydesk` component, so it must be set here rather than
# in `main/CMakeLists.txt`.
#
# The desktop treats input arriving after five seconds of quiet as a terminal
# that has just reconnected, and answers it with `resync()` -- a full compose,
# a terminal re-setup and an invalidated front buffer, which resends the whole
# screen. That is right for a serial terminal, where silence means the far end
# went away. IT IS WRONG HERE, because this board has no terminal to reconnect
# to: its input comes from the touch controller through display.c's own td_vterm.
# So the first tap after the watch had been sitting idle looked exactly like a
# fresh session and repainted everything, which the operator reported as the
# screen refreshing on the first touch after a few minutes. It had been doing
# that since the port existed.
#
# 0 disables the heuristic -- the idiom td_config.h documents for this setting,
# and the same one TD_ACK_TIMEOUT_MS uses here. The link-lost resync is a
# separate test and still runs, so a genuinely dead link still recovers.
idf_build_set_property(COMPILE_DEFINITIONS "TD_RECONNECT_SILENCE_MS=0" APPEND)

# Frame pacing off for the same kind of reason: the mechanism assumes a remote
# terminal on a serial line. After each frame the desktop sends ESC[5n and
# waits for a status reply before the next frame, so a slow terminal (PuTTY)
# never has two frames queued. Here the terminal is this board -- display.c's
# td_vterm, which answers ESC[5n with ESC[0n (src/vterm.c), and that reply is
# injected back as desktop input, so pacing is answered every time and never
# turns itself off. Every frame therefore pays a query, a flush and a reply
# for a round trip that is measured in microseconds and controls nothing.
# TD_ACK_TIMEOUT_MS=0 is the documented way to turn it off (td_config.h).
idf_build_set_property(COMPILE_DEFINITIONS "TD_ACK_TIMEOUT_MS=0" APPEND)

# Apps open maximised (frames and title bars kept; dialogs and tools are not
# affected -- src/wm.c, td_win_create). On a 40x26 panel an app that asks for a
# desktop-sized window has most of its content below row 26, which is off the
# glass: the Bluetooth window's own WIN_H is 34. Maximised, an app gets the
# whole desk area and its layout code needs no change at all.
idf_build_set_property(COMPILE_DEFINITIONS "TD_OPEN_MAXIMIZED=1" APPEND)

# No On-screen keyboard in the Start menu. A 40-column panel cannot hold the
# keys at a size a finger can hit, so the app is not usable here, and this board
# has a Bluetooth keyboard. The keyboard itself is still built and still opens
# from Sign in and the kiosk way out -- this removes the icon, not the feature.
idf_build_set_property(COMPILE_DEFINITIONS "TD_HIDE_OSK_APP=1" APPEND)

# --- WOLFSSH_STOREHANDLE is GONE, WITH THE SSH SERVER
#
# It used to stop an aborted SFTP session leaking SD-card file descriptors --
# measured on this board on 2026-11-12: five killed transfers and the card
# refused every open, because wolfSSH's teardown only closes the descriptors it
# recorded in a handle list, and that list is built only when this macro is set.
#
# The SSH server was retired on 2026-12-07 (core-log entry 40) in favour of the
# Reticulum shell, so the define has nothing left to apply to: wolfSSH is no
# longer compiled, and the descriptor leak it worked around cannot happen.
# core-log.md carries the mechanism; this file carries only what is still live.
