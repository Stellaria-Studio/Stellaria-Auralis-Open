cmake_minimum_required(VERSION 3.26)

if(NOT APPLE)
    message(FATAL_ERROR "AuralisVirtualMicrophone is an Apple Audio Server Plug-in")
endif()
if(NOT CMAKE_GENERATOR STREQUAL "Xcode")
    message(FATAL_ERROR "Configure with Xcode Beta: cmake -G Xcode ...")
endif()

project(AuralisVirtualMicrophone VERSION 0.1.0 LANGUAGES C)

set(CMAKE_OSX_DEPLOYMENT_TARGET "26.0" CACHE STRING "Minimum macOS release")
set(AURALIS_CONTROLLER_TEAM_ID "" CACHE STRING
    "Developer ID Team allowed to control Ashm; empty is ad-hoc development only")

add_library(AuralisVirtualMicrophone MODULE
    Driver/AuralisVirtualMicrophone.c
)

target_compile_features(AuralisVirtualMicrophone PRIVATE c_std_11)
target_compile_options(AuralisVirtualMicrophone PRIVATE
    -Wall -Wextra -Werror -Wno-four-char-constants
)
target_link_libraries(AuralisVirtualMicrophone PRIVATE
    "-framework CoreAudio"
    "-framework CoreFoundation"
)

set_target_properties(AuralisVirtualMicrophone PROPERTIES
    BUNDLE TRUE
    BUNDLE_EXTENSION "driver"
    PREFIX ""
    OUTPUT_NAME "AuralisVirtualMicrophone"
    MACOSX_BUNDLE_INFO_PLIST
        "${CMAKE_CURRENT_SOURCE_DIR}/Resources/Info.plist"
    XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
    XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "NO"
    XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Manual"
    XCODE_ATTRIBUTE_PRODUCT_BUNDLE_IDENTIFIER
        "com.stellaria.auralis.virtual-microphone"
    XCODE_ATTRIBUTE_MACOSX_DEPLOYMENT_TARGET "26.0"
)

# A local development plug-in still needs a coherent Mach-O signature for
# Core Audio to load it. Public distribution requires Developer ID signing.
add_custom_command(TARGET AuralisVirtualMicrophone POST_BUILD
    COMMAND /usr/bin/codesign --force --sign -
        --identifier "com.stellaria.auralis.virtual-microphone"
        "$<TARGET_BUNDLE_DIR:AuralisVirtualMicrophone>"
    VERBATIM
)

add_executable(AuralisRingCreate
    Helper/AuralisRingCreate.c
)
target_include_directories(AuralisRingCreate PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/Driver"
)
target_compile_features(AuralisRingCreate PRIVATE c_std_11)
target_compile_options(AuralisRingCreate PRIVATE
    -Wall -Wextra -Werror -Wno-four-char-constants
)
target_link_libraries(AuralisRingCreate PRIVATE
    "-framework CoreFoundation"
    "-framework Security"
)
if(AURALIS_CONTROLLER_TEAM_ID)
    target_compile_definitions(AuralisRingCreate PRIVATE
        AURALIS_CONTROLLER_TEAM_ID="${AURALIS_CONTROLLER_TEAM_ID}"
    )
endif()
set_target_properties(AuralisRingCreate PROPERTIES
    OUTPUT_NAME "com.stellaria.auralis.ring-create"
    XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED "NO"
    XCODE_ATTRIBUTE_CODE_SIGNING_REQUIRED "NO"
    XCODE_ATTRIBUTE_CODE_SIGN_STYLE "Manual"
    XCODE_ATTRIBUTE_MACOSX_DEPLOYMENT_TARGET "26.0"
)
add_custom_command(TARGET AuralisRingCreate POST_BUILD
    COMMAND /usr/bin/codesign --force --sign -
        --identifier "com.stellaria.auralis.ring-create"
        "$<TARGET_FILE:AuralisRingCreate>"
    VERBATIM
)
