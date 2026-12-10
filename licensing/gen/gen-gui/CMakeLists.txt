cmake_minimum_required(VERSION 3.22)
project(NivelLicenseGenGUI VERSION 1.0.0)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if (MSVC)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
endif()

include(FetchContent)
FetchContent_Declare(
    JUCE
    GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
    GIT_TAG 8.0.12
    GIT_SHALLOW TRUE
)
FetchContent_MakeAvailable(JUCE)

juce_add_gui_app(NivelLicenseGenGUI
    PRODUCT_NAME "NivelLicenseGen"
    COMPANY_NAME "Carlos Figueroa Music")

target_sources(NivelLicenseGenGUI PRIVATE Main.cpp)

target_compile_definitions(NivelLicenseGenGUI PRIVATE
    JUCE_WEB_BROWSER=0
    JUCE_USE_CURL=0)

target_link_libraries(NivelLicenseGenGUI PRIVATE
    juce::juce_gui_extra
    juce::juce_cryptography
    juce::juce_product_unlocking
    juce::juce_recommended_config_flags
    juce::juce_recommended_lto_flags
    juce::juce_recommended_warning_flags)
