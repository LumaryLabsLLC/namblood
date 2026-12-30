# NAM Blood as a plugin: CLAP, VST3 and AU from one CLAP implementation (clap-wrapper).
# Built by `make plugin` from the repo root, after `make plugin-deps` and `make lib`.
cmake_minimum_required(VERSION 3.21)
set(CMAKE_OSX_DEPLOYMENT_TARGET 15.0 CACHE STRING "")
set(CMAKE_OSX_ARCHITECTURES arm64 CACHE STRING "")
project(nam-blood-plugin VERSION 0.1.2 LANGUAGES C CXX OBJC OBJCXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(NAMB_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(CLAP_SDK_ROOT ${NAMB_ROOT}/third_party/clap)
set(VST3_SDK_ROOT ${NAMB_ROOT}/third_party/vst3sdk)
set(AUDIOUNIT_SDK_ROOT ${NAMB_ROOT}/third_party/AudioUnitSDK)
set(CLAP_WRAPPER_DOWNLOAD_DEPENDENCIES FALSE)
add_subdirectory(${NAMB_ROOT}/third_party/clap-wrapper clap-wrapper)

add_library(nam-blood-impl STATIC nam_blood_clap.cpp plugin_gui_mac.mm)
target_compile_options(nam-blood-impl PRIVATE $<$<COMPILE_LANGUAGE:OBJCXX>:-fobjc-arc>)
target_link_libraries(nam-blood-impl PUBLIC
  clap
  ${NAMB_ROOT}/vendor/lib/libnamb.a
  "-framework AppKit" "-framework Foundation" "-framework Security" "-framework CoreAudio"
  "-framework AudioToolbox" "-framework AudioUnit" "-framework CoreFoundation" "-framework CoreMIDI")

make_clapfirst_plugins(
  TARGET_NAME nam-blood
  IMPL_TARGET nam-blood-impl
  OUTPUT_NAME "NAM Blood"
  ENTRY_SOURCE nam_blood_entry.cpp
  BUNDLE_IDENTIFIER "org.namblood.plugin"
  BUNDLE_VERSION ${PROJECT_VERSION}
  COPY_AFTER_BUILD FALSE
  PLUGIN_FORMATS CLAP VST3 AUV2
  ASSET_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/plugins
  RESOURCE_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/resources
  AUV2_MANUFACTURER_NAME "NAM Blood"
  AUV2_MANUFACTURER_CODE "NmBl"
  AUV2_SUBTYPE_CODE "NmBd"
  AUV2_INSTRUMENT_TYPE "aumf"
)
