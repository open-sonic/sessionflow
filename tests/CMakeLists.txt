include(FetchContent)

FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.8.1
    GIT_SHALLOW TRUE
    SYSTEM
)
FetchContent_MakeAvailable(Catch2)

add_executable(sessionflow_tests
    audio_buffer_tests.cpp
    audio_file_tests.cpp
    audio_files_tests.cpp
    audio_graph_tests.cpp
    audio_io_tests.cpp
    autosave_tests.cpp
    clip_streamer_tests.cpp
    database_tests.cpp
    delay_compensation_tests.cpp
    device_block_tests.cpp
    device_listing_tests.cpp
    gain_tests.cpp
    history_tests.cpp
    hosted_processor_tests.cpp
    level_meter_tests.cpp
    library_index_tests.cpp
    metronome_tests.cpp
    midi_file_tests.cpp
    midi_input_collector_tests.cpp
    mixer_tests.cpp
    peak_cache_tests.cpp
    plugin_folders_tests.cpp
    project_file_tests.cpp
    project_tests.cpp
    resampler_tests.cpp
    sidechain_tests.cpp
    smoother_tests.cpp
    snapshot_handoff_tests.cpp
    spsc_queue_tests.cpp
    time_map_tests.cpp
    time_tests.cpp
    transport_tests.cpp
    version_tests.cpp
)
target_include_directories(sessionflow_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(sessionflow_tests PRIVATE SESSIONFLOW_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data")
target_link_libraries(sessionflow_tests PRIVATE
    sessionflow_core
    sessionflow_model
    sessionflow_engine
    sessionflow_media
    sessionflow_midi
    sessionflow_plugins
    sessionflow_devices
    sessionflow_library
    sessionflow_warnings
    Catch2::Catch2WithMain
)

include(Catch)
catch_discover_tests(sessionflow_tests)

add_executable(sessionflow_test_plugin_host support/test_plugin_host.cpp)
target_include_directories(sessionflow_test_plugin_host PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sessionflow_test_plugin_host PRIVATE sessionflow_plugins sessionflow_warnings)
add_dependencies(sessionflow_tests sessionflow_test_plugin_host)

add_executable(sessionflow_test_autosave_writer support/autosave_writer.cpp)
target_include_directories(sessionflow_test_autosave_writer PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(sessionflow_test_autosave_writer PRIVATE sessionflow_model sessionflow_warnings)
add_dependencies(sessionflow_tests sessionflow_test_autosave_writer)
target_compile_definitions(sessionflow_tests PRIVATE
    SESSIONFLOW_TEST_PLUGIN_HOST="$<TARGET_FILE:sessionflow_test_plugin_host>"
    SESSIONFLOW_TEST_AUTOSAVE_WRITER="$<TARGET_FILE:sessionflow_test_autosave_writer>"
)
