cmake_minimum_required(VERSION 3.20)
project(FC27DaylightProbe LANGUAGES CXX)

if(NOT DEFINED RESHADE_SDK_INCLUDE OR NOT EXISTS "${RESHADE_SDK_INCLUDE}/reshade.hpp")
    message(FATAL_ERROR "Set RESHADE_SDK_INCLUDE to the ReShade add-on SDK include directory containing reshade.hpp")
endif()

add_library(fc27_daylight_probe SHARED FC27-Daylight-Probe.cpp)
target_include_directories(fc27_daylight_probe PRIVATE "${RESHADE_SDK_INCLUDE}")
target_compile_features(fc27_daylight_probe PRIVATE cxx_std_17)
target_compile_definitions(fc27_daylight_probe PRIVATE UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX)
if(MSVC)
    target_compile_options(fc27_daylight_probe PRIVATE /W3 /utf-8)
endif()
set_target_properties(fc27_daylight_probe PROPERTIES
    OUTPUT_NAME "00-FC27-Daylight-Probe"
    PREFIX ""
    SUFFIX ".addon64"
)
