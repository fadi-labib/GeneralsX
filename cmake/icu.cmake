# ICU4C for the engine.
#
# Preference order:
# 1. find_package(ICU) from vcpkg or the system on non-Windows platforms (C API: uc, data)
# 2. Runtime LoadLibrary of OS icu.dll on Windows
#
# Windows always uses IcuLoader for the UTF conversion exports, without ICU headers
# or import libraries. If the DLL or either export is missing, conversion falls back to Win32 CP_UTF8.
# Windows tests also link ICU from vcpkg when available, to compare it with IcuLoader.

add_library(deps_icu STATIC)

set(RTS_ICU_LINKED FALSE)
set(RTS_ICU_DYNAMIC FALSE)

if(NOT WIN32 OR RTS_BUILD_OPTION_TESTS)
    find_package(ICU QUIET COMPONENTS uc OPTIONAL_COMPONENTS data)
endif()

if(WIN32)
    set(RTS_ICU_DYNAMIC TRUE)
    target_compile_definitions(deps_icu PUBLIC RTS_ICU_DYNAMIC)
    message(STATUS "ICU4C: IcuLoader resolves UTF conversion exports from icu.dll; Win32 fallback if unavailable")
elseif(ICU_FOUND)
    set(RTS_ICU_LINKED TRUE)
    target_link_libraries(deps_icu PUBLIC ICU::uc)
    if(TARGET ICU::data)
        target_link_libraries(deps_icu PUBLIC ICU::data)
    endif()
    target_compile_definitions(deps_icu PUBLIC RTS_HAS_ICU)
    message(STATUS "ICU4C: linked via find_package")
elseif(EMSCRIPTEN)
    # GeneralsX @build dx8wasm - the browser build has no vcpkg, and Emscripten's wchar_t is 32-bit,
    # so utf8.cpp needs linked ICU (it #errors without it). Use Emscripten's ICU port: -sUSE_ICU
    # installs the unicode/ headers into the sysroot at compile time and links libicu_common (plus
    # stub data: only the u_strTo/FromUTF* converters are used, which need no ICU data) at link
    # time, picking the -mt variant under -pthread. PUBLIC so z_generals' link gets the flag too.
    set(RTS_ICU_LINKED TRUE)
    target_compile_options(deps_icu PUBLIC -sUSE_ICU=1)
    target_link_options(deps_icu PUBLIC -sUSE_ICU=1)
    target_compile_definitions(deps_icu PUBLIC RTS_HAS_ICU)
    message(STATUS "ICU4C: Emscripten port (-sUSE_ICU=1)")
else()
    message(FATAL_ERROR "ICU4C is required on non-Windows platforms. Install libicu or enable vcpkg.")
endif()

add_feature_info(IcuLinked RTS_ICU_LINKED "Link ICU4C into the engine")
add_feature_info(IcuDynamic RTS_ICU_DYNAMIC "Load OS icu.dll at runtime")
