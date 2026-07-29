cmake_minimum_required(VERSION 3.16)
project(hid VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ── Backend selection ────────────────────────────────────────────────────────
# ONE backend TU compiles — the header (include/hid/hid.h) is the whole
# contract, so adding a backend never touches consumers.
#
#   iohid  macOS IOHIDManager   mouse + keyboard + gamepad, hardware timestamps
#   sdl3   SDL3 gamepad         GAMEPADS ONLY (mapping DB, hotplug, all OSes)
#   null   nothing              init() fails cleanly; consumers still link
#
# That "gamepads only" is the live tradeoff, and it is a consequence of hid
# compiling a single backend: choosing sdl3 on macOS trades IOHIDManager's raw
# mouse/keyboard for controller support. It is deliberately interim. The A/B
# measurement (SDL3 mouse latency/timestamps vs IOHIDManager) decides the
# endgame: if SDL3 measures equal, this backend grows to cover mouse+keyboard;
# if it does not, hid needs to COMPOSE backends (gamepads from SDL3, pointer
# from the native one) — a module change, not a backend change.
#
# The editor does not depend on this: its keyboard/mouse come from the ImGui
# platform backend and the window-ops seam, not from hid.
set(HID_BACKEND "auto" CACHE STRING "hid backend: auto|iohid|sdl3|null")
set_property(CACHE HID_BACKEND PROPERTY STRINGS auto iohid sdl3 null)

set(HID_BACKEND_RESOLVED "${HID_BACKEND}")
if(HID_BACKEND STREQUAL "auto")
    # SDL3::SDL3 exists only when the engine already found SDL3 (i.e. an
    # ENGINE_WINDOW_BACKEND=sdl3 build), so `auto` means: gamepads via SDL3
    # where SDL3 is in play, otherwise the best native backend available.
    if(TARGET SDL3::SDL3)
        set(HID_BACKEND_RESOLVED "sdl3")
    elseif(APPLE)
        set(HID_BACKEND_RESOLVED "iohid")
    else()
        set(HID_BACKEND_RESOLVED "null")
    endif()
endif()

if(HID_BACKEND_RESOLVED STREQUAL "iohid")
    set(HID_BACKEND_SRC src/hid_iohid.cpp)
elseif(HID_BACKEND_RESOLVED STREQUAL "sdl3")
    if(NOT TARGET SDL3::SDL3)
        find_package(SDL3 CONFIG QUIET)
        if(NOT SDL3_FOUND)
            message(FATAL_ERROR "HID_BACKEND=sdl3 but SDL3 was not found "
                                "(brew install sdl3 / apt install libsdl3-dev).")
        endif()
    endif()
    set(HID_BACKEND_SRC src/hid_sdl3.cpp)
else()
    set(HID_BACKEND_SRC src/hid_null.cpp)
endif()
message(STATUS "hid: backend = ${HID_BACKEND_RESOLVED}")

add_library(hid STATIC ${HID_BACKEND_SRC})
add_library(hid::hid ALIAS hid)

target_include_directories(hid PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(HID_BACKEND_RESOLVED STREQUAL "iohid")
    target_link_libraries(hid PUBLIC
        "-framework IOKit"
        "-framework CoreFoundation"
    )
elseif(HID_BACKEND_RESOLVED STREQUAL "sdl3")
    target_link_libraries(hid PUBLIC SDL3::SDL3)
endif()

find_package(Threads REQUIRED)
target_link_libraries(hid PUBLIC Threads::Threads)

# ── hid_dump — standalone verifier (list devices, stream raw events) ────────
add_executable(hid_dump tools/hid_dump.cpp)
target_link_libraries(hid_dump PRIVATE hid)

# ── ring_test — SPSC ring + clock correctness, no hardware/permission needed ─
add_executable(hid_ring_test tests/ring_test.cpp)
target_link_libraries(hid_ring_test PRIVATE hid)

# ── null-backend link gauntlet — built on EVERY platform ─────────────────────
# hid_null.cpp is what Windows/Linux compile until their real backends land.
# A declaration added to hid.h and implemented only in the platform backend
# is a link error that surfaces months later when a port begins (audit C.3:
# deviceGeneration). Linking the full Context surface against the null
# backend here turns that rot into an immediate, every-build failure.
add_library(hid_null_backend STATIC src/hid_null.cpp)
target_include_directories(hid_null_backend PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(hid_null_backend PUBLIC Threads::Threads)
add_executable(hid_null_link_check tests/null_link_check.cpp)
target_link_libraries(hid_null_link_check PRIVATE hid_null_backend)

# ── sdl3 gamepad gauntlet — hardware-free via SDL's virtual joystick ─────────
# Attaches a VIRTUAL gamepad, so hotplug, device info, button/axis diffing and
# the HID usage mapping are all verified on any machine and in CI with nothing
# plugged in. Only meaningful when the sdl3 backend is the one compiled.
if(HID_BACKEND_RESOLVED STREQUAL "sdl3")
    add_executable(hid_sdl3_gamepad_test tests/sdl3_gamepad_test.cpp)
    target_link_libraries(hid_sdl3_gamepad_test PRIVATE hid SDL3::SDL3)
endif()
