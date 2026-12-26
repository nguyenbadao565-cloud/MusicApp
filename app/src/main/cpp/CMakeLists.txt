cmake_minimum_required(VERSION 3.22.1)
project("hires_audio" LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

set(THIRD_PARTY_DIR ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

# Oboe is vendored (subset of 1.11.2) so the build works offline.
add_subdirectory(${THIRD_PARTY_DIR}/oboe ${CMAKE_CURRENT_BINARY_DIR}/oboe)

add_library(
    hires_audio
    SHARED
    audio_engine.cpp
    usb_audio_host.cpp
    decoder_factory.cpp
    wav_decoder.cpp
    flac_decoder.cpp
    alac_decoder.cpp
    dsd_decoder.cpp
    sacd_iso.cpp
    sacd_decoder.cpp
    sacd_extract.cpp
    metadata_reader.cpp
    dsp/peq.cpp
    native_bridge.cpp
    third_party/alac/ALACDecoder.cpp
    third_party/alac/ALACBitUtilities.c
    third_party/alac/EndianPortable.c
    third_party/alac/ag_dec.c
    third_party/alac/dp_dec.c
    third_party/alac/matrix_dec.c
)

target_include_directories(
    hires_audio
    PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
    ${THIRD_PARTY_DIR}/dr_libs
    ${THIRD_PARTY_DIR}/alac
)

# Apple's ALAC reference decoder is third-party C/C++ code; keep its warnings
# quiet. (One local fix lives in EndianPortable.c: it now detects ARM/ARM64 as
# little-endian instead of only x86.)
set_source_files_properties(
    third_party/alac/ALACDecoder.cpp
    third_party/alac/ALACBitUtilities.c
    third_party/alac/EndianPortable.c
    third_party/alac/ag_dec.c
    third_party/alac/dp_dec.c
    third_party/alac/matrix_dec.c
    PROPERTIES COMPILE_OPTIONS "-w"
)

find_library(log-lib log)

target_link_libraries(
    hires_audio
    oboe
    ${log-lib}
    m
)

# 64-bit atomics / thread helpers on 32-bit ARM ABIs.
if(ANDROID_ABI STREQUAL "armeabi-v7a")
    target_link_libraries(hires_audio atomic)
endif()
