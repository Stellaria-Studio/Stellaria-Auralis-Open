cmake_minimum_required(VERSION 3.26)

project(Stellaria_Auralis VERSION 0.2.0 LANGUAGES C CXX)

if(APPLE)
    enable_language(OBJCXX)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
option(AURALIS_BUILD_TESTS "Build portable Auralis tests" ON)
option(AURALIS_BUILD_APP "Build the Qt/QML desktop product" ON)
option(AURALIS_BUILD_STYLE_GALLERY "Build the standalone Stellaria Qt component gallery" OFF)

option(AURALIS_PORTABLE_AUDIO_ONLY "Build audio adapters without Qt or a BasicX SDK checkout" OFF)
if(AURALIS_PORTABLE_AUDIO_ONLY)
    include(cmake/PortableAudio.cmake)
    return()
endif()

set(BASICX_BUILD_SAMPLES OFF CACHE BOOL "" FORCE)
set(BASICX_BUILD_TESTS OFF CACHE BOOL "" FORCE)
set(STELLARIA_BASICX_ROOT
    "${CMAKE_CURRENT_SOURCE_DIR}/../Stellaria-BasicX"
    CACHE PATH "Path to the Stellaria BasicX checkout")
if(NOT EXISTS "${STELLARIA_BASICX_ROOT}/CMakeLists.txt")
    message(FATAL_ERROR
        "Stellaria BasicX was not found at '${STELLARIA_BASICX_ROOT}'. "
        "Set -DSTELLARIA_BASICX_ROOT to a separately obtained BasicX checkout, "
        "or enable AURALIS_PORTABLE_AUDIO_ONLY for the standalone audio build.")
endif()
add_subdirectory("${STELLARIA_BASICX_ROOT}" "${CMAKE_BINARY_DIR}/BasicX")
set(STELLARIA_SOF_AUDIO_SOURCE_DIR
    "${STELLARIA_BASICX_ROOT}/runtime/src/SOF/Audio"
    CACHE PATH "Basic-authoritative SOF Audio source directory")
if(NOT TARGET Stellaria_SOF_Audio)
    add_subdirectory("${STELLARIA_SOF_AUDIO_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/SOFAudio")
endif()

set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)

# Auralis One uses QtCore for its shared product ViewModel even in headless
# acceptance tests; Quick is needed only by the desktop executable.
find_package(Qt6 6.8 REQUIRED COMPONENTS Core Gui Multimedia Concurrent)

# Qt 6.8 exports an AGL link flag even when building Metal applications.
# Recent Apple SDKs no longer ship AGL linker stubs; Qt's own binary retains
# its system runtime dependency, but Auralis does not call the legacy API.
if(APPLE AND TARGET WrapOpenGL::WrapOpenGL)
    execute_process(COMMAND xcrun --sdk macosx --show-sdk-path
        OUTPUT_VARIABLE AURALIS_MACOS_SDK OUTPUT_STRIP_TRAILING_WHITESPACE)
    if(NOT EXISTS "${AURALIS_MACOS_SDK}/System/Library/Frameworks/AGL.framework")
        get_target_property(AURALIS_OPENGL_LIBRARIES
            WrapOpenGL::WrapOpenGL INTERFACE_LINK_LIBRARIES)
        list(FILTER AURALIS_OPENGL_LIBRARIES EXCLUDE REGEX "AGL")
        set_property(TARGET WrapOpenGL::WrapOpenGL PROPERTY
            INTERFACE_LINK_LIBRARIES "${AURALIS_OPENGL_LIBRARIES}")
    endif()
endif()

# Model/package/graph code shared unchanged by macOS and Windows. OS audio,
# UI, and device discovery deliberately live outside this target.
add_library(AuralisPortableCore STATIC
    Sources/Core/AudioDSP.cpp
    Sources/Core/ZipStoredArchive.cpp
    Sources/Core/VoiceAdapterPackage.cpp
    Sources/Core/SafeRVCImporter.cpp
    Sources/Core/AuralisPackage.cpp
    Sources/Core/InferenceGraph.cpp
    Sources/Core/RVCModelPlan.cpp
    Sources/Core/RVCExecutionResources.cpp
    Sources/Core/RVCExecutionSession.mm
    Sources/Core/RealtimeConversionPipeline.mm
    Sources/Core/RVCCompositeLowerer.cpp
    Sources/Core/RVCNativeTaskPackage.cpp
    Sources/Core/RVCNativeTargetPack.cpp
    Sources/Core/RVCNativeRuntime.cpp
    Sources/Core/RVCRetrievalIndex.cpp
    Sources/Core/NeuralAssetLocator.cpp
    Sources/Core/NeuralModelAssetInspector.cpp
    Sources/Core/RMVPEOnnxImporter.cpp
    Sources/Core/RMVPEWeightCanonicalizer.cpp
    Sources/Core/FCPEModelImporter.cpp
    Sources/Core/HuBERTModelImporter.cpp
    Sources/Core/NeuralFrontendSessions.mm
    Sources/Core/NeuralFrontendNativeCoverage.cpp
    Sources/Workstation/AuralisSongGraph.cpp
    Sources/Workstation/AuralisModelIntake.cpp
)
if(WIN32)
    target_sources(AuralisPortableCore PRIVATE
        Sources/Core/FCPEWeightCanonicalizerWindows.cpp)
else()
    target_sources(AuralisPortableCore PRIVATE
        Sources/Core/FCPEWeightCanonicalizer.cpp)
endif()
if(NOT APPLE)
    # These session implementations contain no Objective-C; keep their
    # historical filenames while compiling them as portable C++.
    set_source_files_properties(
        Sources/Core/NeuralFrontendSessions.mm
        Sources/Core/RVCExecutionSession.mm
        Sources/Core/RealtimeConversionPipeline.mm
        Tests/RealtimeConversionPipelineTests.mm
        PROPERTIES LANGUAGE CXX)
endif()
target_include_directories(AuralisPortableCore PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/Sources/Core
    ${CMAKE_CURRENT_SOURCE_DIR}/Sources/Workstation
)
target_link_libraries(AuralisPortableCore PUBLIC
    Stellaria_SOF_Audio
    Stellaria_BasicX_TensorSession
    Stellaria_BasicX_ProviderPlatform
    Stellaria_BasicX_ComputePlatform
    Stellaria_BasicX_SPX
    Qt6::Core
)
if(APPLE)
    target_link_libraries(AuralisPortableCore PUBLIC
        Stellaria_BasicX_HardwareQualification
        "-framework Accelerate")
endif()
target_compile_features(AuralisPortableCore PUBLIC cxx_std_20)

add_library(AuralisPlatform STATIC
    Sources/AppServices/AuralisComponentProcess.cpp
    Sources/AppServices/AuralisProductModel.cpp
    Sources/AppServices/AuralisModelComponents.cpp
    Sources/AppServices/AuralisNativeTaskRegistry.cpp
    Sources/AppServices/AuralisRealtimeSettings.cpp
    Sources/AppServices/RVCOfflineJob.cpp
    Sources/AppServices/BasicXService.cpp
    Sources/AppServices/AppearanceSettings.cpp
    Sources/AppServices/LocalAudioServices.cpp
)
target_include_directories(AuralisPlatform PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/Sources/AppServices
    ${CMAKE_CURRENT_SOURCE_DIR}/Sources/Audio
)
target_link_libraries(AuralisPlatform PUBLIC
    AuralisPortableCore
    Stellaria_BasicX_ProviderPlatform
    Qt6::Gui
    Qt6::Multimedia Qt6::Concurrent
)

if(WIN32)
    target_sources(AuralisPlatform PRIVATE
        Sources/Audio/WASAPIDeviceCatalog.cpp
        Sources/Audio/WASAPIRealtimeAudioEngine.cpp)
    target_compile_definitions(AuralisPlatform PUBLIC AURALIS_AUDIO_WASAPI=1)
    target_link_libraries(AuralisPlatform PRIVATE ole32 uuid)
elseif(APPLE)
    target_sources(AuralisPlatform PRIVATE
        Sources/Audio/CoreAudioDeviceCatalogQt.cpp
        Sources/Audio/CoreAudioEngine.mm
        Sources/Audio/CoreAudioRealtimeAudioEngine.mm)
    target_compile_definitions(AuralisPlatform PUBLIC AURALIS_AUDIO_COREAUDIO=1)
    target_link_libraries(AuralisPlatform PRIVATE
        "-framework AudioToolbox" "-framework AudioUnit"
        "-framework CoreAudio" "-framework CoreFoundation")
    set_source_files_properties(
        Sources/Audio/CoreAudioEngine.mm
        Sources/Audio/CoreAudioRealtimeAudioEngine.mm
        PROPERTIES COMPILE_FLAGS "-fobjc-arc -fmodules")
else()
    target_sources(AuralisPlatform PRIVATE
        Sources/Audio/PortableDeviceCatalog.cpp
        Sources/Audio/PortableRealtimeAudioEngine.cpp)
endif()

target_link_libraries(AuralisPlatform PUBLIC Qt6::Core)

if(AURALIS_BUILD_APP OR AURALIS_BUILD_STYLE_GALLERY)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Qml Quick QuickControls2)
    qt_standard_project_setup(REQUIRES 6.8)
    add_subdirectory(Sources/UI/StyleKit)
endif()

if(AURALIS_BUILD_APP)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Gui Qml Quick QuickControls2)
    qt_standard_project_setup(REQUIRES 6.8)

    qt_add_executable(StellariaAuralis
        WIN32 MACOSX_BUNDLE
        Sources/UI/main.cpp
    )
    if(WIN32)
        target_sources(StellariaAuralis PRIVATE Resources/AuralisOne.rc)
    elseif(APPLE)
        target_sources(StellariaAuralis PRIVATE Sources/UI/MacWindowAppearance.mm)
        set_source_files_properties(Resources/Icons/AuralisOne.icns PROPERTIES
            MACOSX_PACKAGE_LOCATION Resources)
        target_sources(StellariaAuralis PRIVATE Resources/Icons/AuralisOne.icns)
    endif()
    qt_add_resources(StellariaAuralis "auralis_brand_assets"
        PREFIX "/"
        FILES Resources/Icons/AuralisOne.png)
    target_link_libraries(StellariaAuralis PRIVATE
        AuralisPlatform StellariaStyleKitplugin
        Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2
    )
    set_target_properties(StellariaAuralis PROPERTIES
        OUTPUT_NAME "Stellaria Auralis"
        MACOSX_BUNDLE_BUNDLE_NAME "Stellaria Auralis"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.stellaria.auralis"
        MACOSX_BUNDLE_ICON_FILE "AuralisOne.icns"
        WIN32_EXECUTABLE TRUE
    )
    qt_add_qml_module(StellariaAuralis
        URI Stellaria.Auralis
        VERSION 1.0
        QML_FILES
            Sources/UI/Main.qml
            Sources/UI/Components/AuralisCard.qml
            Sources/UI/Components/AuralisIcon.qml
            Sources/UI/Components/AuralisScrollBar.qml
            Sources/UI/Components/PageTitle.qml
            Sources/UI/Components/SectionHeading.qml
            Sources/UI/Components/AudioRoutePicker.qml
            Sources/UI/Components/AudioResultList.qml
            Sources/UI/Components/AuroraBackground.qml
            Sources/UI/Components/AuralisButton.qml
            Sources/UI/Components/AuralisCheckBox.qml
            Sources/UI/Components/AuralisComboBox.qml
            Sources/UI/Components/AuralisProgressBar.qml
            Sources/UI/Components/AuralisSlider.qml
            Sources/UI/Components/AuralisTextArea.qml
            Sources/UI/Components/AuralisTextField.qml
            Sources/UI/Components/BrandLockup.qml
            Sources/UI/Components/MetricPill.qml
            Sources/UI/Components/NavButton.qml
            Sources/UI/Views/HomeView.qml
            Sources/UI/Views/TaskWorkspaceView.qml
            Sources/UI/Views/OfflineInferenceView.qml
            Sources/UI/Views/WorksView.qml
            Sources/UI/Views/CoverView.qml
            Sources/UI/Views/CoverWorkspace.qml
            Sources/UI/Views/MidiSingerView.qml
            Sources/UI/Views/AudioToMidiView.qml
            Sources/UI/Views/AudioServiceWorkspace.qml
            Sources/UI/Views/MusicGenerationView.qml
            Sources/UI/Views/VocalProductionView.qml
            Sources/UI/Views/TextToSpeechView.qml
            Sources/UI/Views/RealtimeTuningView.qml
            Sources/UI/Views/VoiceTrainingView.qml
            Sources/UI/Views/StudioView.qml
            Sources/UI/Views/TimelineView.qml
            Sources/UI/Views/NodeGraphView.qml
            Sources/UI/Views/ModelLibraryView.qml
            Sources/UI/Views/ModelComponentsView.qml
            Sources/UI/Views/RealtimeSettingsPanel.qml
            Sources/UI/Views/CharacterVoiceView.qml
            Sources/UI/Views/RealtimeView.qml
            Sources/UI/Views/SettingsView.qml
    )
    if(APPLE)
        set(AURALIS_CAPABILITY_PACK_OUTPUT
            "$<TARGET_BUNDLE_CONTENT_DIR:StellariaAuralis>/Resources/CapabilityPacks")
    else()
        set(AURALIS_CAPABILITY_PACK_OUTPUT
            "$<TARGET_FILE_DIR:StellariaAuralis>/CapabilityPacks")
    endif()
    add_custom_command(TARGET StellariaAuralis POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E make_directory
            "${AURALIS_CAPABILITY_PACK_OUTPUT}"
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            "${CMAKE_CURRENT_SOURCE_DIR}/Resources/CapabilityPacks"
            "${AURALIS_CAPABILITY_PACK_OUTPUT}"
        COMMENT "Embedding declarative Auralis capability packs"
        VERBATIM
    )
    install(TARGETS StellariaAuralis BUNDLE DESTINATION . RUNTIME DESTINATION .)
endif()

if(AURALIS_BUILD_STYLE_GALLERY)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Gui Qml Quick QuickControls2)
    qt_standard_project_setup(REQUIRES 6.8)
    qt_add_library(StellariaMotionLab STATIC)
    qt_add_qml_module(StellariaMotionLab
        URI Stellaria.StyleGallery VERSION 1.0
        OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Stellaria/StyleGallery"
        QML_FILES Sources/UI/StyleKit/Gallery.qml Sources/UI/StyleKit/MotionStudy.qml Sources/UI/StyleKit/MotionCatalog.js)
    target_link_libraries(StellariaMotionLab PUBLIC StellariaStyleKitplugin Qt6::Quick Qt6::QuickControls2)
    qt_add_executable(StellariaStyleGallery WIN32 MACOSX_BUNDLE Sources/UI/StyleGalleryMain.cpp)
    if(APPLE)
        target_sources(StellariaStyleGallery PRIVATE Sources/UI/MacWindowAppearance.mm)
    endif()
    target_link_libraries(StellariaStyleGallery PRIVATE StellariaMotionLabplugin Qt6::Core Qt6::Gui Qt6::Qml Qt6::Quick Qt6::QuickControls2)
    set_target_properties(StellariaStyleGallery PROPERTIES
        OUTPUT_NAME "Stellaria UI Gallery"
        MACOSX_BUNDLE_BUNDLE_NAME "Stellaria UI Gallery"
        MACOSX_BUNDLE_GUI_IDENTIFIER "com.stellaria.stylegallery")
endif()

if(AURALIS_BUILD_TESTS)
    enable_testing()
    if(AURALIS_BUILD_STYLE_GALLERY)
        find_package(Qt6 6.8 REQUIRED COMPONENTS Test)
        qt_add_executable(AuralisMotionLabTests Sources/UI/StyleGalleryMain.cpp)
        if(APPLE)
            target_sources(AuralisMotionLabTests PRIVATE Sources/UI/MacWindowAppearance.mm)
        endif()
        target_compile_definitions(AuralisMotionLabTests PRIVATE AURALIS_MOTION_TESTING=1)
        target_link_libraries(AuralisMotionLabTests PRIVATE StellariaMotionLabplugin Qt6::Test Qt6::Quick Qt6::QuickControls2)
        add_test(NAME AuralisMotionLabTests COMMAND AuralisMotionLabTests --motion-smoke)
        set_tests_properties(AuralisMotionLabTests PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 25)
    endif()
    if(AURALIS_BUILD_APP)
        add_test(NAME AuralisCoverWorkflowTests COMMAND StellariaAuralis --cover-workflow-smoke --ui-check)
        set_tests_properties(AuralisCoverWorkflowTests PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 20)
        add_test(NAME AuralisStyleInteractionTests COMMAND StellariaAuralis --interaction-smoke --ui-check)
        set_tests_properties(AuralisStyleInteractionTests PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 20)
        add_test(NAME AuralisPageHeaderTests COMMAND StellariaAuralis --header-smoke)
        set_tests_properties(AuralisPageHeaderTests PROPERTIES
            ENVIRONMENT "QT_QPA_PLATFORM=offscreen" TIMEOUT 20)
    endif()
    function(auralis_portable_test name source)
        add_executable(${name} ${source})
        target_link_libraries(${name} PRIVATE AuralisPortableCore)
        add_test(NAME ${name} COMMAND ${name} ${ARGN})
        set_tests_properties(${name} PROPERTIES SKIP_RETURN_CODE 77)
    endfunction()
    auralis_portable_test(AudioClockDriftTests "${STELLARIA_SOF_AUDIO_SOURCE_DIR}/tests/AudioClockDriftTests.cpp")
    auralis_portable_test(AuralisAudioAdapterTests Tests/AuralisAudioAdapterTests.cpp)
    auralis_portable_test(AuralisSongGraphTests Tests/AuralisSongGraphTests.cpp)
    auralis_portable_test(RealtimeConversionPipelineTests Tests/RealtimeConversionPipelineTests.mm)
    if(APPLE)
        set_source_files_properties(Tests/RealtimeConversionPipelineTests.mm
            PROPERTIES COMPILE_FLAGS "-fobjc-arc -fmodules")
    endif()
    add_executable(LocalAudioServicesTests Tests/LocalAudioServicesTests.cpp)
    target_link_libraries(LocalAudioServicesTests PRIVATE AuralisPlatform)
    add_test(NAME LocalAudioServicesTests COMMAND LocalAudioServicesTests)
    find_package(Python3 3.9 REQUIRED COMPONENTS Interpreter)
    foreach(script test_audio_jobs test_local_audio_file_operations test_local_audio_worker)
        add_test(NAME "${script}" COMMAND "${Python3_EXECUTABLE}" -B
            "${CMAKE_CURRENT_SOURCE_DIR}/Tests/${script}.py")
    endforeach()
endif()

add_executable(AuralisModelCompiler tools/AuralisModelCompiler.cpp)
target_link_libraries(AuralisModelCompiler PRIVATE AuralisPortableCore)
