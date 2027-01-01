cmake_minimum_required(VERSION 3.25)
project(Glance VERSION 0.2.0 LANGUAGES C CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
# Static CRT: a single self-contained exe, no VC++ redistributable needed.
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
set(CMAKE_INTERPROCEDURAL_OPTIMIZATION_RELEASE ON)

add_compile_options(/utf-8 /MP $<$<CONFIG:Release>:/Zi>)
add_compile_definitions(UNICODE _UNICODE NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS)

set(TP ${CMAKE_SOURCE_DIR}/third_party)

# ---- Scintilla (editing component) ----
file(GLOB SCI_SRC ${TP}/scintilla/src/*.cxx)
add_library(scintilla STATIC ${SCI_SRC}
  ${TP}/scintilla/win32/HanjaDic.cxx ${TP}/scintilla/win32/ListBox.cxx ${TP}/scintilla/win32/PlatWin.cxx
  ${TP}/scintilla/win32/ScintillaWin.cxx ${TP}/scintilla/win32/SurfaceD2D.cxx ${TP}/scintilla/win32/SurfaceGDI.cxx)
target_include_directories(scintilla PUBLIC ${TP}/scintilla/include PRIVATE ${TP}/scintilla/src)
target_compile_options(scintilla PRIVATE /W0)

# ---- Lexilla (lexers) ----
file(GLOB LEX_SRC ${TP}/lexilla/lexlib/*.cxx ${TP}/lexilla/lexers/*.cxx)
add_library(lexilla STATIC ${LEX_SRC})  # (its list of lexers is src/lexers.cpp)
target_include_directories(lexilla PUBLIC ${TP}/lexilla/include ${TP}/lexilla/lexlib)
target_link_libraries(lexilla PUBLIC scintilla)
target_compile_definitions(lexilla PUBLIC LEXILLA_NO_EXPORT)
target_compile_options(lexilla PRIVATE /W0)

# ---- md4c (Markdown parser) ----
add_library(md4c STATIC ${TP}/md4c/md4c.c)
target_include_directories(md4c PUBLIC ${TP}/md4c)
target_compile_options(md4c PRIVATE /W0)

# ---- libvterm (terminal emulation) ----
file(GLOB VTERM_SRC ${TP}/libvterm/src/*.c)
add_library(vterm STATIC ${VTERM_SRC})
target_include_directories(vterm PUBLIC ${TP}/libvterm/include PRIVATE ${TP}/libvterm/src)
target_compile_definitions(vterm PRIVATE INLINE=inline)
target_compile_options(vterm PRIVATE /W0 /std:c11)

# ---- Glance ----
file(GLOB_RECURSE APP_SRC CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/src/*.cpp)
add_executable(glance WIN32 ${APP_SRC} ${CMAKE_SOURCE_DIR}/res/glance.rc)
target_include_directories(glance PRIVATE ${CMAKE_SOURCE_DIR}/src ${CMAKE_SOURCE_DIR}/res ${CMAKE_BINARY_DIR})
# TypeScript's lib.*.d.ts (res/tslib) packed into one compressed resource; src/lang/tslib.cpp unpacks it on first use.
add_executable(glance-packlib ${CMAKE_SOURCE_DIR}/tools/packlib.cpp)
target_link_libraries(glance-packlib PRIVATE cabinet)
file(GLOB TSLIB_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/res/tslib/*)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/tslib.bin
  COMMAND glance-packlib ${CMAKE_SOURCE_DIR}/res/tslib ${CMAKE_BINARY_DIR}/tslib.bin
  DEPENDS glance-packlib ${TSLIB_FILES} VERBATIM)
# The same for Python: typeshed's declarations of the standard library (res/typeshed).
file(GLOB_RECURSE TYPESHED_FILES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/res/typeshed/*)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/typeshed.bin
  COMMAND glance-packlib ${CMAKE_SOURCE_DIR}/res/typeshed ${CMAKE_BINARY_DIR}/typeshed.bin
  DEPENDS glance-packlib ${TYPESHED_FILES} VERBATIM)
# And PDFium (third_party/pdfium/bin: the DLL and its licences): src/pdfdoc.cpp unpacks and loads it when the first PDF is
# opened, after comparing it with this hash.
file(GLOB_RECURSE PDFIUM_FILES CONFIGURE_DEPENDS ${TP}/pdfium/bin/*)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/pdfium.bin
  COMMAND glance-packlib ${TP}/pdfium/bin ${CMAKE_BINARY_DIR}/pdfium.bin
  DEPENDS glance-packlib ${PDFIUM_FILES} VERBATIM)
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${TP}/pdfium/bin/pdfium.dll)
file(SHA256 ${TP}/pdfium/bin/pdfium.dll PDFIUM_SHA256)
set_source_files_properties(${CMAKE_SOURCE_DIR}/src/pdfdoc.cpp PROPERTIES
  COMPILE_DEFINITIONS "PDFIUM_SHA256=\"${PDFIUM_SHA256}\"" INCLUDE_DIRECTORIES ${TP}/pdfium/include)
set_source_files_properties(${CMAKE_SOURCE_DIR}/res/glance.rc PROPERTIES
  OBJECT_DEPENDS "${CMAKE_BINARY_DIR}/tslib.bin;${CMAKE_BINARY_DIR}/typeshed.bin;${CMAKE_BINARY_DIR}/pdfium.bin")
target_compile_options(glance PRIVATE /W3 /wd4244 /wd4267 /wd4996)
target_link_libraries(glance PRIVATE scintilla lexilla md4c vterm
  d2d1 dwrite d3d11 dxgi windowscodecs imm32 uxtheme dwmapi shlwapi shell32 ole32 oleaut32 comctl32 msimg32 version dbghelp winhttp cabinet bcrypt)
target_link_options(glance PRIVATE /MANIFEST:NO)
if(CMAKE_BUILD_TYPE STREQUAL "Release")
  target_compile_options(glance PRIVATE /O2)
  # The user interface is built for size: most of the code, run once per click or frame. What goes through whole files,
  # repositories or workspaces stays with /O2, as do src/lang, Scintilla and the lexers.
  file(GLOB UI_SRC ${CMAKE_SOURCE_DIR}/src/*.cpp)
  foreach(hot base csv diffview editor_lang files foldercmp format gfx hugedoc hunk jsonl lexstyle linediff logview markdown
      outline patch search symbols textio texttools)
    list(REMOVE_ITEM UI_SRC ${CMAKE_SOURCE_DIR}/src/${hot}.cpp)
  endforeach()
  set_source_files_properties(${UI_SRC} PROPERTIES COMPILE_OPTIONS /O1)
  # PDB is written next to the exe (not shipped); crash.log stacks are symbolized from it when present.
  # /PDBALTPATH: the exe is given to others, and would carry the full path of the build folder.
  target_link_options(glance PRIVATE /DEBUG /OPT:REF /OPT:ICF /PDBALTPATH:glance.pdb)
endif()
# The lambda processor of /std:c++20 takes the copy of a captured reference ([=] or [name] with const wstring& name) for
# noexcept: without memory for it the program ends there, whatever catches (MSVC 14.44). The earlier one is right. Not for
# the languages (src/lang/*/): they capture by reference, and it does not take all of their code. (Appended: /O1 stays.)
# When it says C2440 "initializer list": a [copy] lambda in a [&] lambda in a [copy] lambda: write out what the middle one captures.
file(GLOB COPY_SRC ${CMAKE_SOURCE_DIR}/src/*.cpp ${CMAKE_SOURCE_DIR}/src/lang/*.cpp)
set_property(SOURCE ${COPY_SRC} APPEND PROPERTY COMPILE_OPTIONS /Zc:lambda-)

# ---- Installer (installer/setup.cpp): the stub, then Glance-Setup.exe = stub + compressed glance.exe ----
add_executable(glance-setup-stub WIN32 ${CMAKE_SOURCE_DIR}/installer/setup.cpp ${CMAKE_SOURCE_DIR}/installer/setup.rc)
target_compile_options(glance-setup-stub PRIVATE /W3 $<$<CONFIG:Release>:/O1>)
target_link_libraries(glance-setup-stub PRIVATE cabinet shell32 ole32 comctl32 user32 gdi32 advapi32)
target_link_options(glance-setup-stub PRIVATE /MANIFEST:NO $<$<CONFIG:Release>:/OPT:REF> $<$<CONFIG:Release>:/OPT:ICF>)
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/Glance-Setup.exe
  COMMAND glance-setup-stub --pack $<TARGET_FILE:glance> ${CMAKE_BINARY_DIR}/Glance-Setup.exe
  DEPENDS glance glance-setup-stub VERBATIM)
add_custom_target(setup ALL DEPENDS ${CMAKE_BINARY_DIR}/Glance-Setup.exe)
