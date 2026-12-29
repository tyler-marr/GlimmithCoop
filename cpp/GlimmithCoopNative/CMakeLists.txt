set(TARGET GlimmithCoopNative)
add_library(${TARGET} SHARED
    dllmain.cpp
    bridge.cpp
    probe.cpp
    net_tcp.cpp
    session.cpp
    steam.cpp
)
target_include_directories(${TARGET} PRIVATE .)
target_link_libraries(${TARGET} PUBLIC UE4SS)
# Keep the build machine's folder names out of the released DLL.
if(MSVC)
    target_link_options(${TARGET} PRIVATE "/PDBALTPATH:%_PDB%")
endif()
