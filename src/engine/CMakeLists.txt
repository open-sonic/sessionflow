add_library(sessionflow_engine
    audio_device.cpp
    audio_io.cpp
    device_block.cpp
    metronome.cpp
    project_snapshots.cpp
    time_map.cpp
    transport.cpp
)
target_link_libraries(sessionflow_engine
    PUBLIC sessionflow_core sessionflow_model
    PRIVATE rtaudio sessionflow_warnings
)
