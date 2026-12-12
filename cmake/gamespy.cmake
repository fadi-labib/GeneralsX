set(GS_OPENSSL FALSE)
set(GAMESPY_SERVER_NAME "server.cnc-online.net")

if(WIN32 AND NOT DEFINED gamespy_SHARED_LIBS)
    # GeneralsX @feature fbraz 26/11/2026 Windows DLLs do not auto-export data globals (gcd_gamename, gcd_secret_key);
    # keep GameSpy static on WIN32 even when SDL3_image sets BUILD_SHARED_LIBS=ON in cache.
    set(gamespy_SHARED_LIBS OFF CACHE BOOL "Build GameSpy as a static library on Windows" FORCE)
endif()

FetchContent_Declare(
    gamespy
    GIT_REPOSITORY https://github.com/TheSuperHackers/GamespySDK.git
    GIT_TAG        07e3d15c500415abc281efb74322ab6d9c857eb8
)

if(SAGE_USE_GAMESPY)
    FetchContent_MakeAvailable(gamespy)
else()
    # GeneralsX @build Codex 04/08/2026 Preserve shared data declarations without linking unsupported browser sockets.
    FetchContent_GetProperties(gamespy)
    if(NOT gamespy_POPULATED)
        FetchContent_Populate(gamespy)
    endif()
    add_library(gamespy_disabled INTERFACE)
    target_include_directories(gamespy_disabled INTERFACE
        ${gamespy_SOURCE_DIR}/include
        ${gamespy_SOURCE_DIR}/include/gamespy
    )
    add_library(gamespy::gamespy ALIAS gamespy_disabled)
endif()

# GeneralsX @build dx8wasm - GameSpy selects its OS via _UNIX/_LINUX (derived from
# __linux__/__APPLE__), which emscripten doesn't define, so it hits an #error.
# Emscripten is POSIX with BSD sockets (WebSocket-backed at runtime), so route it
# through GameSpy's Unix path. Multiplayer runtime itself is a later plan; this
# just lets the SDK compile+link. PUBLIC so GameEngine TUs including GameSpy
# headers inherit the same platform selection. With SAGE_USE_GAMESPY=OFF only the
# header-only gamespy_disabled target exists; it gets the same selector so the
# engine TUs that still include GameSpy headers compile.
if(EMSCRIPTEN)
    # GameSpy builds one static lib per component; set the platform selector on
    # each. The GIT_TAG above is pinned, so this list is stable.
    foreach(_gs gscommon gscdkey gschat gsgp gsgstats gsgt2 gshttp gsinterface
                gsnatneg gspeer gspinger gspt gsqr gsqr2 gssake gssc
                gsserverbrowsing gsvoice2 gswebservices gamespy gamespy_disabled)
        if(TARGET ${_gs})
            # _UNIX/_LINUX drive the GameSpy headers (gscommon.h/gsplatform.h only
            # test __linux__ to derive those two), so they are PUBLIC. Some GameSpy
            # .c files switch on the __linux__ builtin directly, so it is set too,
            # but PRIVATE: exported, it reached ~800 engine TUs, where libc++'s
            # <atomic> then picked a 32-bit __cxx_contention_t against the library's
            # 64-bit one (the __libcpp_atomic_monitor signature-mismatch link
            # warning) and engine code took its Linux-desktop branches.
            get_target_property(_gs_type ${_gs} TYPE)
            if(_gs_type STREQUAL "INTERFACE_LIBRARY")
                target_compile_definitions(${_gs} INTERFACE _UNIX _LINUX)
            else()
                target_compile_definitions(${_gs} PUBLIC _UNIX _LINUX)
                target_compile_definitions(${_gs} PRIVATE __linux__)
            endif()
        endif()
    endforeach()
endif()
