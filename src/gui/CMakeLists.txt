add_library(CemuGui INTERFACE)
target_include_directories(CemuGui INTERFACE "interface")

if(ANDROID)
    add_subdirectory(androidgui)
    target_link_libraries(CemuGui INTERFACE CemuAndroidGui)
endif()
