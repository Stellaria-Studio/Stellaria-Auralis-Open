if(TARGET Stellaria_SOF_Audio)
    return()
endif()

add_library(Stellaria_SOF_Audio STATIC
    AdaptiveAudioClock.cpp
    AudioDSP.cpp
)
target_include_directories(Stellaria_SOF_Audio PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/../..")
target_compile_features(Stellaria_SOF_Audio PUBLIC cxx_std_20)
if(APPLE)
    target_link_libraries(Stellaria_SOF_Audio PRIVATE "-framework Accelerate")
endif()

option(STELLARIA_SOF_AUDIO_BUILD_TESTS "Build standalone SOF Audio tests" OFF)
if(STELLARIA_SOF_AUDIO_BUILD_TESTS)
    enable_testing()
    add_executable(Stellaria_SOFAudioTests tests/AudioClockDriftTests.cpp)
    target_link_libraries(Stellaria_SOFAudioTests PRIVATE Stellaria_SOF_Audio)
    add_test(NAME Stellaria_SOFAudioTests COMMAND Stellaria_SOFAudioTests)
    add_executable(Stellaria_SOFAudioDSPTests tests/AudioDSPTests.cpp)
    target_link_libraries(Stellaria_SOFAudioDSPTests PRIVATE Stellaria_SOF_Audio)
    add_test(NAME Stellaria_SOFAudioDSPTests COMMAND Stellaria_SOFAudioDSPTests)
endif()
