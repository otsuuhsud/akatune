cmake_minimum_required(VERSION 3.22)
project(AkaTune VERSION 0.1.0)

include(FetchContent)
FetchContent_Declare(JUCE GIT_REPOSITORY https://github.com/juce-framework/JUCE.git
                          GIT_TAG 8.0.4 GIT_SHALLOW ON)
FetchContent_MakeAvailable(JUCE)

juce_add_plugin(AkaTune
    COMPANY_NAME "MyCompany"
    PLUGIN_MANUFACTURER_CODE Myco
    PLUGIN_CODE Akat
    FORMATS VST3
    PRODUCT_NAME "Aka Tune"
    IS_SYNTH FALSE
    NEEDS_MIDI_INPUT FALSE
    COPY_PLUGIN_AFTER_BUILD TRUE)   # installe le .vst3 dans le dossier VST3 systeme (Windows: C:/Program Files/Common Files/VST3)

target_sources(AkaTune PRIVATE Source/Plugin.cpp)
target_compile_definitions(AkaTune PUBLIC JUCE_WEB_BROWSER=0 JUCE_USE_CURL=0 JUCE_VST3_CAN_REPLACE_VST2=0)
target_link_libraries(AkaTune PRIVATE juce::juce_audio_processors
                      PUBLIC juce::juce_recommended_config_flags juce::juce_recommended_warning_flags)
