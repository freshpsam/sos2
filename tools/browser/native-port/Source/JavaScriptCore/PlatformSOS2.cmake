include(PlatformJSCOnly.cmake)

# ARM32 builds the code a page runs only under a debugger or a profiler for
# size (the inspector's backend, half a megabyte of it), as WebCore's cold
# code (Source/WebCore/PlatformSOS2.cmake). Unified sources come bundled by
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
