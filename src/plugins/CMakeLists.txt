add_library(sessionflow_plugins
    child_process.cpp
    hosted_processor.cpp
    ipc_signal.cpp
    plugin_folders.cpp
    plugin_host.cpp
    shared_memory.cpp
)
target_link_libraries(sessionflow_plugins
    PUBLIC sessionflow_core sessionflow_engine
    PRIVATE Threads::Threads sessionflow_warnings
)
if(WIN32)
    target_compile_definitions(sessionflow_plugins PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # shm_open is in librt before glibc 2.34.
    target_link_libraries(sessionflow_plugins PRIVATE rt)
endif()
