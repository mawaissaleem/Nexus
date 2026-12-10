# Test suite CMake configuration

set(TEST_TARGETS
    test_fuzzy
    test_utf8
    test_desktop_entry
    test_ranking
    test_ranking_eval
    test_calculator
    test_url_provider
    test_unit_provider
    test_dangerous_command
    test_database
    test_alias
    test_file_search
    test_config
    test_json
    test_xdg
    test_theme
    test_query
    test_executor
    test_action_dispatcher
    test_search_engine
    test_async_search_coordinator
    test_database_migrations
    test_shortcut
    test_global_shortcut
    test_app_indexer
    test_app_provider
    test_file_indexer
    test_file_watcher
    test_app_watcher
    test_cli
    test_plugin_protocol
    test_plugin_provider
    test_plugin_loader
    test_plugin_web
    test_plugin_system
    test_run_action
    test_settings_dialog
    test_launcher_copy
    test_ui_accessibility
    test_match_markup
    test_clipboard_provider
    test_ipc
    test_hotkey_backend
    test_gnome_keybinding
    test_integration
    test_failure
    test_services
)

# Each test links the smallest layer it needs (see CMakeLists.txt), so layering is enforced at link time.
set(TEST_LIBS_DEFAULT nexus_providers)
set(TEST_LIBS_test_fuzzy nexus_utils)
set(TEST_LIBS_test_utf8 nexus_utils)
set(TEST_LIBS_test_json nexus_utils)
set(TEST_LIBS_test_xdg nexus_utils)
set(TEST_LIBS_test_theme nexus_utils)
set(TEST_LIBS_test_shortcut nexus_utils)
set(TEST_LIBS_test_global_shortcut nexus_utils)
set(TEST_LIBS_test_query nexus_core)
set(TEST_LIBS_test_executor nexus_core)
set(TEST_LIBS_test_action_dispatcher nexus_core)
set(TEST_LIBS_test_config nexus_core)
set(TEST_LIBS_test_async_search_coordinator nexus_core)
set(TEST_LIBS_test_database nexus_index)
set(TEST_LIBS_test_database_migrations nexus_index)
set(TEST_LIBS_test_app_indexer nexus_index)
set(TEST_LIBS_test_app_watcher nexus_index)
set(TEST_LIBS_test_desktop_entry nexus_core nexus_index)
set(TEST_LIBS_test_file_watcher nexus_index)
set(TEST_LIBS_test_cli nexus_app)
set(TEST_LIBS_test_plugin_loader nexus_app)
set(TEST_LIBS_test_launcher_copy nexus_core)
set(TEST_LIBS_test_ipc nexus_providers)
set(TEST_LIBS_test_hotkey_backend nexus_utils)
set(TEST_LIBS_test_gnome_keybinding nexus_core)
set(TEST_LIBS_test_integration nexus_app)
set(TEST_LIBS_test_failure nexus_providers)
set(TEST_LIBS_test_services nexus_app)

foreach(test_name ${TEST_TARGETS})
    add_executable(${test_name} ${test_name}.cpp)
    target_compile_options(${test_name} PRIVATE -UNDEBUG)
    if(DEFINED TEST_LIBS_${test_name})
        target_link_libraries(${test_name} PRIVATE ${TEST_LIBS_${test_name}})
    else()
        target_link_libraries(${test_name} PRIVATE ${TEST_LIBS_DEFAULT})
    endif()
    add_test(NAME ${test_name} COMMAND ${test_name})
endforeach()

# Include-level layering check: catches header-only and unlinked wrong-direction includes.
add_test(NAME test_layering
    COMMAND ${CMAKE_COMMAND} "-DSRC=${CMAKE_SOURCE_DIR}" -P ${CMAKE_CURRENT_SOURCE_DIR}/check_layering.cmake)

# Each fixture breaks one rule on purpose; the check must reject it with the matching message.
function(add_layering_fixture_test fixture expected_message)
    add_test(NAME test_layering_rejects_${fixture}
        COMMAND ${CMAKE_COMMAND} "-DSRC=${CMAKE_CURRENT_SOURCE_DIR}/layering_fixtures/${fixture}"
                -P ${CMAKE_CURRENT_SOURCE_DIR}/check_layering.cmake)
    set_tests_properties(test_layering_rejects_${fixture} PROPERTIES PASS_REGULAR_EXPRESSION "${expected_message}")
endfunction()
add_layering_fixture_test(unknown_dir "unknown layer directory")
add_layering_fixture_test(angle_include "core may not include nexus/ui")
add_layering_fixture_test(relative_include "relative \\.\\./ include")


target_compile_definitions(test_action_dispatcher PRIVATE NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
# test_theme scans src/ui for stray colour literals.
target_compile_definitions(test_plugin_web PRIVATE NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_compile_definitions(test_plugin_system PRIVATE NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")
target_compile_definitions(test_theme PRIVATE NEXUS_SOURCE_DIR="${CMAKE_SOURCE_DIR}")

# Qt-linked UI test: compiles the one ui source it needs and runs on the offscreen platform (no X server).
target_sources(test_launcher_copy PRIVATE ${CMAKE_SOURCE_DIR}/src/ui/copy_result.cpp)
target_link_libraries(test_launcher_copy PRIVATE Qt${QT_VERSION_MAJOR}::Gui)
set_tests_properties(test_launcher_copy PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

target_sources(test_run_action PRIVATE ${CMAKE_SOURCE_DIR}/src/ui/copy_result.cpp ${CMAKE_SOURCE_DIR}/src/ui/run_action.cpp)
target_link_libraries(test_run_action PRIVATE Qt${QT_VERSION_MAJOR}::Widgets)
set_tests_properties(test_run_action PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# The headers are listed so AUTOMOC generates their signal code.
target_sources(test_settings_dialog PRIVATE
    ${CMAKE_SOURCE_DIR}/src/ui/settings_dialog.cpp ${CMAKE_SOURCE_DIR}/src/ui/theme.cpp
    ${CMAKE_SOURCE_DIR}/include/nexus/ui/settings_dialog.hpp ${CMAKE_SOURCE_DIR}/include/nexus/ui/theme.hpp)
target_link_libraries(test_settings_dialog PRIVATE Qt${QT_VERSION_MAJOR}::Widgets)
set_tests_properties(test_settings_dialog PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen)

# Launcher window + result rows + settings dialog, all offscreen. TIMEOUT so a stuck modal fails fast.
target_sources(test_ui_accessibility PRIVATE
    ${CMAKE_SOURCE_DIR}/src/ui/launcher_window.cpp ${CMAKE_SOURCE_DIR}/src/ui/result_widget.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/match_markup.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/settings_dialog.cpp ${CMAKE_SOURCE_DIR}/src/ui/theme.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/query_manager.cpp ${CMAKE_SOURCE_DIR}/src/ui/run_action.cpp
    ${CMAKE_SOURCE_DIR}/src/ui/copy_result.cpp
    ${CMAKE_SOURCE_DIR}/include/nexus/ui/launcher_window.hpp ${CMAKE_SOURCE_DIR}/include/nexus/ui/settings_dialog.hpp
    ${CMAKE_SOURCE_DIR}/include/nexus/ui/theme.hpp ${CMAKE_SOURCE_DIR}/include/nexus/ui/query_manager.hpp
    ${CMAKE_SOURCE_DIR}/include/nexus/ui/result_widget.hpp)
target_link_libraries(test_ui_accessibility PRIVATE Qt${QT_VERSION_MAJOR}::Widgets)
set_tests_properties(test_ui_accessibility PROPERTIES ENVIRONMENT QT_QPA_PLATFORM=offscreen TIMEOUT 60)

# Starts the real shortcut manager with a fake session; no X server or bus needed.
target_sources(test_global_shortcut PRIVATE
    ${CMAKE_SOURCE_DIR}/src/ui/global_shortcut.cpp ${CMAKE_SOURCE_DIR}/src/ui/portal_shortcut.cpp
    ${CMAKE_SOURCE_DIR}/include/nexus/ui/global_shortcut.hpp ${CMAKE_SOURCE_DIR}/include/nexus/ui/portal_shortcut.hpp)
target_link_libraries(test_global_shortcut PRIVATE Qt${QT_VERSION_MAJOR}::Core Qt${QT_VERSION_MAJOR}::DBus X11::X11)

# Local-socket test: uses a per-process socket name, never the running launcher's.
target_sources(test_ipc PRIVATE ${CMAKE_SOURCE_DIR}/src/ui/ipc.cpp)
target_link_libraries(test_ipc PRIVATE Qt${QT_VERSION_MAJOR}::Network)

# Performance suite: the benchmark harness on a small generated tree, failing only far above local numbers.
# With NEXUS_BUILD_BENCH=OFF there is no harness, so the perf label stays empty.
if(NEXUS_BUILD_BENCH)
    add_test(NAME bench_budget
             COMMAND bench_nexus --apps 100 --files 5000 --iters 20 --usage-rows 0,10000
                     --max-query-p95-ms 250 --max-index-ms 2000)
endif()

# Every test gets exactly one label: perf, failure, integration, or unit (everything else).
set(PERF_TESTS bench_budget)
set(FAILURE_TESTS test_failure)
set(INTEGRATION_TESTS test_integration)
get_property(ALL_TESTS DIRECTORY PROPERTY TESTS)
foreach(test_name ${ALL_TESTS})
    if(test_name IN_LIST PERF_TESTS)
        set(label perf)
    elseif(test_name IN_LIST FAILURE_TESTS)
        set(label failure)
    elseif(test_name IN_LIST INTEGRATION_TESTS)
        set(label integration)
    else()
        set(label unit)
    endif()
    set_tests_properties(${test_name} PROPERTIES LABELS ${label})
endforeach()

# One default timeout so a hung test fails in a minute, not after ctest's 1500 s default.
# Tests that set their own TIMEOUT above keep it; the perf test gets more room.
# Register new tests before ALL_TESTS is read above, or they get no timeout.
foreach(test_name ${ALL_TESTS})
    get_test_property(${test_name} TIMEOUT existing_timeout)
    if(NOT existing_timeout)
        set(timeout 60)
        if(test_name IN_LIST PERF_TESTS)
            set(timeout 600)
        endif()
        set_tests_properties(${test_name} PROPERTIES TIMEOUT ${timeout})
    endif()
endforeach()

# Pure markup helper; needs only QtCore.
target_sources(test_match_markup PRIVATE ${CMAKE_SOURCE_DIR}/src/ui/match_markup.cpp)
target_link_libraries(test_match_markup PRIVATE Qt${QT_VERSION_MAJOR}::Core)
