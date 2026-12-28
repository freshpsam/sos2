include(PlatformJSCOnly.cmake)

list(APPEND JavaScriptCore_SOURCES heap/SOS2BlockPool.cpp)

# ARM32 builds the code a page runs only under a debugger or a profiler for
# size (the inspector's backend, half a megabyte of it). The rest keeps
# -O2 even where WebCore uses -Os. Unified sources come bundled by
# top directory (UnifiedSource-inspector-2.cpp).
if (WTF_CPU_ARM)
    foreach (group inspector debugger profiler tools)
        foreach (index RANGE 1 10)
            set_source_files_properties(
                ${JavaScriptCore_DERIVED_SOURCES_DIR}/unified-sources/UnifiedSource-${group}-${index}.cpp
                PROPERTIES COMPILE_OPTIONS -Os)
        endforeach ()
    endforeach ()
endif ()
