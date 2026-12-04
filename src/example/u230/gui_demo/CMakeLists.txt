find_package(OpenGL REQUIRED)
find_package(PkgConfig REQUIRED)
find_package(Threads REQUIRED)
pkg_check_modules(U230_GLFW REQUIRED IMPORTED_TARGET glfw3)

add_library(u230_gui_signals STATIC common/signal.cpp)
target_include_directories(u230_gui_signals PUBLIC common)
add_library(u230_gui_session STATIC common/session.cpp)
target_include_directories(u230_gui_session PUBLIC "${PROJECT_SOURCE_DIR}/include")
target_link_libraries(u230_gui_session PUBLIC u230_gui_signals PRIVATE sdr_driver Threads::Threads)

set(imgui_dir "${CMAKE_CURRENT_SOURCE_DIR}/third_party/imgui")
add_library(u230_demo_imgui STATIC
    ${imgui_dir}/imgui.cpp ${imgui_dir}/imgui_draw.cpp
    ${imgui_dir}/imgui_tables.cpp ${imgui_dir}/imgui_widgets.cpp
    ${imgui_dir}/backends/imgui_impl_glfw.cpp ${imgui_dir}/backends/imgui_impl_opengl3.cpp)
target_include_directories(u230_demo_imgui PUBLIC "${imgui_dir}" "${imgui_dir}/backends")
target_link_libraries(u230_demo_imgui PUBLIC PkgConfig::U230_GLFW OpenGL::GL PRIVATE ${CMAKE_DL_LIBS})

add_executable(u230_gui_demo linux/main.cpp)
target_link_libraries(u230_gui_demo PRIVATE u230_gui_session sdr_driver u230_demo_imgui)

add_executable(u230_gui_signal_test tests/signal_test.cpp)
target_link_libraries(u230_gui_signal_test PRIVATE u230_gui_signals)
add_test(NAME u230_gui_signal COMMAND u230_gui_signal_test)
add_executable(u230_gui_session_test tests/session_test.cpp)
target_link_libraries(u230_gui_session_test PRIVATE u230_gui_session sdr_driver)
add_test(NAME u230_gui_mock COMMAND u230_gui_session_test)
set_tests_properties(u230_gui_mock PROPERTIES TIMEOUT 15)
find_program(U230_XVFB_RUN xvfb-run)
find_program(U230_XAUTH xauth)
if(U230_XVFB_RUN AND U230_XAUTH)
    add_test(NAME u230_gui_window COMMAND "${U230_XVFB_RUN}" -a $<TARGET_FILE:u230_gui_demo> --smoke-test)
    set_tests_properties(u230_gui_window PROPERTIES TIMEOUT 15)
endif()
