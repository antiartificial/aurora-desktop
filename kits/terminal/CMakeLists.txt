add_library(aurora_terminal_pty STATIC pty_session.cpp)
target_include_directories(aurora_terminal_pty PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aurora_terminal_pty PRIVATE util)

add_executable(test_terminal_pty test_pty_session.cpp)
target_link_libraries(test_terminal_pty PRIVATE aurora_terminal_pty)
add_test(NAME terminal_pty COMMAND test_terminal_pty)
set_tests_properties(terminal_pty PROPERTIES TIMEOUT 10)

# Pinned libvterm 0.3.3. Build the parser/state/screen layers only; the UI uses
# Aurora's own font and canvas APIs and has no GTK/VTE dependency.
add_library(aurora_libvterm STATIC
    vendor/libvterm/src/encoding.c
    vendor/libvterm/src/keyboard.c
    vendor/libvterm/src/mouse.c
    vendor/libvterm/src/parser.c
    vendor/libvterm/src/pen.c
    vendor/libvterm/src/screen.c
    vendor/libvterm/src/state.c
    vendor/libvterm/src/unicode.c
    vendor/libvterm/src/vterm.c)
target_include_directories(aurora_libvterm PUBLIC vendor/libvterm/include PRIVATE vendor/libvterm/src)

add_library(aurora_terminal_vterm STATIC vterm_terminal.cpp)
target_include_directories(aurora_terminal_vterm PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(aurora_terminal_vterm PUBLIC aurora_libvterm aurora_ui aurora_terminal_pty)

add_executable(test_terminal_vterm test_vterm_terminal.cpp)
target_link_libraries(test_terminal_vterm PRIVATE aurora_terminal_vterm)
add_test(NAME terminal_vterm COMMAND test_terminal_vterm)

# First party terminal window. Keep the UI loop in aurora::ui and the emulator
# and PTY bridge in aurora_terminal_vterm; neither needs a separate widget runtime.
add_executable(aurora-terminal terminal_app.cpp)
target_link_libraries(aurora-terminal PRIVATE aurora_terminal_vterm aurora_ui_tk)
