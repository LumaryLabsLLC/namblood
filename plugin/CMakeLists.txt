# NAM Blood as plugins, the effect and the synth: CLAP, VST3 and (macOS) AU from one CLAP
# implementation (clap-wrapper). Built by `make plugin` from the repo root, after `make plugin-deps`
# and `make lib`. On Windows tools/build_windows.ps1 compiles the same files without CMake, which
# Visual Studio's build tools do not always come with: keep its lists in step.
cmake_minimum_required(VERSION 3.21)
set(CMAKE_OSX_DEPLOYMENT_TARGET 15.0 CACHE STRING "")
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "")
project(nam-blood-plugin VERSION 0.1.2 LANGUAGES C CXX)
if(APPLE)
  enable_language(OBJC)
  enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_CXX_VISIBILITY_PRESET hidden)
set(CMAKE_VISIBILITY_INLINES_HIDDEN ON)

set(NAMB_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(CLAP_SDK_ROOT ${NAMB_ROOT}/third_party/clap)
set(VST3_SDK_ROOT ${NAMB_ROOT}/third_party/vst3sdk)
set(AUDIOUNIT_SDK_ROOT ${NAMB_ROOT}/third_party/AudioUnitSDK)
set(CLAP_WRAPPER_DOWNLOAD_DEPENDENCIES FALSE)
add_subdirectory(${NAMB_ROOT}/third_party/clap-wrapper clap-wrapper)

if(APPLE)
  add_library(nam-blood-impl STATIC nam_blood_clap.cpp plugin_gui_mac.mm)
  target_compile_options(nam-blood-impl PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
  target_link_libraries(nam-blood-impl PUBLIC
    clap
    ${NAMB_ROOT}/vendor/lib/libnamb.a
    "-framework AppKit" "-framework Foundation" "-framework Security" "-framework CoreAudio"
    "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreFoundation" "-framework CoreMIDI")
  set(NAMB_FORMATS CLAP VST3 AUV2)
  set(NAMB_RESOURCES RESOURCE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/resources)
else()
  # The engine's own objects, not the library: that is one piece with the TONE3000 client and the
  # updater, which would ask for curl, libsecret and OpenSSL in every DAW.
  file(GLOB_RECURSE NAMB_OBJECTS ${NAMB_ROOT}/build/obj/nam/*.o)
  list(APPEND NAMB_OBJECTS ${NAMB_ROOT}/build/obj/namb_engine.o ${NAMB_ROOT}/build/obj/namb_link.o ${NAMB_ROOT}/build/obj/miniaudio_impl.o)
  find_package(PkgConfig REQUIRED)
  pkg_check_modules(GUI REQUIRED IMPORTED_TARGET xcb freetype2 fontconfig libpng)
  add_library(nam-blood-impl STATIC nam_blood_clap.cpp plugin_gui.cpp plugin_gui_x11.cpp)
  target_link_libraries(nam-blood-impl PUBLIC clap ${NAMB_OBJECTS} PkgConfig::GUI asound m dl pthread)
  set(NAMB_FORMATS CLAP VST3)
endif()
target_include_directories(nam-blood-impl PRIVATE ${NAMB_ROOT}/third_party/clap-wrapper/include)

# The AU's two components, and their codes, come from the CLAP itself (kAuFactory).
make_clapfirst_plugins(
  TARGET_NAME nam-blood
  IMPL_TARGET nam-blood-impl
  OUTPUT_NAME "NAM Blood"
  ENTRY_SOURCE nam_blood_entry.cpp
  BUNDLE_IDENTIFIER "org.namblood.plugin"
  BUNDLE_VERSION ${PROJECT_VERSION}
  COPY_AFTER_BUILD FALSE
  PLUGIN_FORMATS ${NAMB_FORMATS}
  ASSET_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/plugins
  ${NAMB_RESOURCES}
)

if(NOT APPLE)
  # Nothing in here meets the DAW's or another plugin's: only the entry points show, and the C++
  # library comes along.
  foreach(t nam-blood_clap nam-blood_vst3)
    target_link_options(${t} PRIVATE
      -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/exports.map -Wl,--gc-sections -Wl,--as-needed
      -static-libstdc++ -static-libgcc -s)
  endforeach()
endif()
