cmake_minimum_required(VERSION 3.20)
project(PcSaveSync C RC)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# statyczny runtime C: jeden plik .exe, bez instalowania VC++ Redistributable
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
# optymalizacja pod rozmiar (mniej pamięci na kod)
set(CMAKE_C_FLAGS_RELEASE "/O1 /DNDEBUG")

add_executable(PcSaveSync WIN32
    src/ui.c
    src/util.c
    src/config.c
    src/locator.c
    src/watcher.c
    src/archive.c
    src/http.c
    src/drive.c
    src/engine.c
    src/app.rc
)

target_compile_options(PcSaveSync PRIVATE /utf-8 /W3 /GS)
# manifest jest w app.rc - linker nie może dodawać drugiego
target_link_options(PcSaveSync PRIVATE /MANIFEST:NO /OPT:REF /OPT:ICF)
target_link_libraries(PcSaveSync PRIVATE
    comctl32 shell32 ole32 uuid winhttp crypt32 psapi shlwapi advapi32 user32 gdi32)
