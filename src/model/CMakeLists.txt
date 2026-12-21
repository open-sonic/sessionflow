add_library(sessionflow_model
    audio_files.cpp
    autosave.cpp
    history.cpp
    project.cpp
    project_file.cpp
)
target_link_libraries(sessionflow_model
    PUBLIC sessionflow_core immer
    PRIVATE nlohmann_json::nlohmann_json sessionflow_warnings
)
if(WIN32)
    target_compile_definitions(sessionflow_model PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX)
endif()
