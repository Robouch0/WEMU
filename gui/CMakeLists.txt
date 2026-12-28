cmake_minimum_required(VERSION 3.16)

project(gui VERSION 0.1 LANGUAGES CXX)


set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)
set(CMAKE_AUTORCC ON)
set(CMAKE_AUTOUIC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Quick QuickControls2 Network LinguistTools)

qt_standard_project_setup(REQUIRES 6.6.2)
find_package(SDL2 REQUIRED)
find_package(SDL2_image REQUIRED)

qt_add_executable(appgui
    src/main.cpp
    src/i18n/AppLanguage.cpp
    src/settings/AppPreferences.cpp
    src/audio/MenuAudio.cpp
    src/audio/MenuMixer.cpp
    src/audio/SpectrumAnalyzer.cpp
    src/gfx/GlobeDots.cpp
    src/input/KeyboardInput.cpp
    src/input/SDLGamepadInput.cpp
    src/input/InputManager.cpp
    src/input/MenuKeyBridge.cpp
    src/input/InputProfileManager.cpp
    src/input/PlayerSeats.cpp
    src/library/TitleScanner.cpp
    src/emulator/EmulatorLauncher.cpp
    src/emulator/GameView.cpp
    src/emulator/MotionSmoother.cpp
    src/emulator/SessionProbe.cpp
    src/emulator/ShaderPreparer.cpp
    src/preview/GamePreviews.cpp
    src/preview/PreviewRecorder.cpp
    src/remote/RemoteGamepadServer.cpp
)


target_sources(appgui PRIVATE
        src/i18n/AppLanguage.hpp
        src/settings/AppPreferences.hpp
        src/audio/MenuAudio.hpp
        src/audio/MenuMixer.hpp
        src/audio/SpectrumAnalyzer.hpp
        src/gfx/DisplaySync.hpp
        src/gfx/FrameGenerator.hpp
        src/gfx/FrameUpscaler.hpp
        src/gfx/GlobeDots.hpp
        src/gfx/GlobeLand.hpp
        src/input/IInputDevice.hpp
        src/input/KeyboardInput.hpp
        src/input/InputManager.hpp
        src/input/MenuKeyBridge.hpp
        src/input/SDLGamepadInput.hpp
        src/input/InputProfile.hpp
        src/input/ControllerMapping.hpp
        src/input/InputProfileManager.hpp
        src/input/PlayerSeats.hpp
        src/library/TitleScanner.hpp
        src/preview/GamePreviews.hpp
        src/preview/PreviewFrames.hpp
        src/preview/PreviewRecorder.hpp
        src/remote/RemoteProtocol.hpp
        src/remote/RemoteGamepadServer.hpp
)

if(APPLE)
    enable_language(OBJCXX)
    set(APPGUI_OBJCXX src/gfx/DisplaySync.mm src/gfx/MetalFrameGenerator.mm src/gfx/MetalFxUpscaler.mm)
    target_sources(appgui PRIVATE ${APPGUI_OBJCXX})
    set_source_files_properties(${APPGUI_OBJCXX} PROPERTIES COMPILE_OPTIONS -fobjc-arc)
    target_link_libraries(appgui PRIVATE "-framework AppKit" "-framework CoreMedia" "-framework CoreVideo" "-framework Metal"
                          "-framework MetalFX" "-framework QuartzCore" "-framework VideoToolbox")
    qt_add_resources(appgui shaders PREFIX "/shaders" BASE src/gfx FILES src/gfx/FrameGenerator.metal)
else()
    target_sources(appgui PRIVATE src/gfx/DisplaySync.cpp)
endif()

set_source_files_properties(qml/components/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_qml_module(appgui
    URI gui
    VERSION 1.0
    QML_FILES
        qml/Main.qml
        qml/pages/IntroSequence.qml
        qml/pages/MainMenu.qml
        qml/pages/SettingsPage.qml
        qml/pages/GameSessionView.qml
        qml/components/Theme.qml
        qml/components/WemuLogo.qml
        qml/components/AccentSwatch.qml
        qml/components/FocusRing.qml
        qml/components/MenuIcon.qml
        qml/components/MenuButton.qml
        qml/components/MenuComboBox.qml
        qml/components/MenuSlider.qml
        qml/components/MenuSwitch.qml
        qml/components/SettingsCard.qml
        qml/components/SettingsRow.qml
        qml/components/SettingsToggleRow.qml
        qml/components/SettingsTabPage.qml
        qml/components/DottedGlobe.qml
        qml/components/SettingsAppearanceTab.qml
        qml/components/SettingsAudioTab.qml
        qml/components/SpectrumBars.qml
        qml/components/ThemeCard.qml
        qml/components/SettingsGeneralTab.qml
        qml/components/SettingsLiveInput.qml
        qml/components/SettingsControllersTab.qml
        qml/components/SettingsPlayersTab.qml
        qml/components/SessionMenuButton.qml
        qml/components/ControllerPreview.qml
        qml/components/ControllerButton.qml
        qml/components/DpadButton.qml
        qml/components/ControllerStick.qml
        qml/components/GamepadPreview.qml
        qml/components/BindingRow.qml
        qml/components/RemoteGamepadBadge.qml
        qml/components/RemoteGamepadPanel.qml
)

qt_add_translations(appgui
    TS_FILES i18n/wemu_fr.ts i18n/wemu_es.ts i18n/wemu_ko.ts
    RESOURCE_PREFIX "/i18n"
)

qt_add_resources(APPGUI_QRC resources.qrc)
target_sources(appgui PRIVATE ${APPGUI_QRC})

set_target_properties(appgui PROPERTIES
    WIN32_EXECUTABLE TRUE
)

target_include_directories(appgui
        PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../core/src/
        ${CMAKE_CURRENT_SOURCE_DIR}/src/input
        ${CMAKE_CURRENT_SOURCE_DIR}/src/library
        ${CMAKE_CURRENT_SOURCE_DIR}/src/emulator
        ${CMAKE_CURRENT_SOURCE_DIR}/src/gfx
        ${CMAKE_CURRENT_SOURCE_DIR}/src/remote
        ${CMAKE_CURRENT_SOURCE_DIR}/src/settings
        ${CMAKE_CURRENT_SOURCE_DIR}/src/preview
        ${Qt6Core_INCLUDE_DIRS}
)

target_link_libraries(appgui
    PRIVATE
        Qt6::Core
        Qt6::Quick
        Qt6::Gui
        Qt6::QuickControls2
        Qt6::Network
        SDL2::SDL2
        SDL2_image::SDL2_image
)
target_compile_definitions(appgui PRIVATE WEMU_CORE_BINARY="$<TARGET_FILE:wemu>")
if(WEMU_ENABLE_LLVM)
    target_compile_definitions(appgui PRIVATE WEMU_GUI_HAS_LLVM=1)
endif()
get_target_property(wemu_core_features core INTERFACE_COMPILE_DEFINITIONS)
if("WEMU_HAS_X64_JIT=1" IN_LIST wemu_core_features)
    target_compile_definitions(appgui PRIVATE WEMU_GUI_HAS_X64_JIT=1)
endif()
if("WEMU_HAS_ARM64_JIT=1" IN_LIST wemu_core_features)
    target_compile_definitions(appgui PRIVATE WEMU_GUI_HAS_ARM64_JIT=1)
endif()
add_dependencies(appgui wemu)
file(GENERATE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/WEMU.desktop" CONTENT
"[Desktop Entry]\nType=Application\nName=WEMU\nComment=Game library and emulator\nExec=\"$<TARGET_FILE:appgui>\"\nIcon=applications-games\nTerminal=false\nCategories=Game;Emulator;\nPrefersNonDefaultGPU=true\n")

add_executable(wemu_library_tests tests/TitleScannerTest.cpp src/library/TitleScanner.cpp src/library/TitleScanner.hpp)
target_include_directories(wemu_library_tests PRIVATE src/library)
target_link_libraries(wemu_library_tests PRIVATE Qt6::Core Qt6::Gui SDL2::SDL2 SDL2_image::SDL2_image)
enable_testing()
add_test(NAME wemu_library_tests COMMAND wemu_library_tests)
add_executable(wemu_launch_environment_tests tests/LaunchEnvironmentTest.cpp)
target_include_directories(wemu_launch_environment_tests PRIVATE src/emulator)
target_link_libraries(wemu_launch_environment_tests PRIVATE Qt6::Core)
add_test(NAME wemu_launch_environment_tests COMMAND wemu_launch_environment_tests)

add_executable(wemu_session_protocol_tests tests/SessionProtocolTest.cpp)
target_include_directories(wemu_session_protocol_tests PRIVATE ../core/src src/emulator)
target_link_libraries(wemu_session_protocol_tests PRIVATE Qt6::Core Qt6::Gui gtest_main)
add_test(NAME wemu_session_protocol_tests COMMAND wemu_session_protocol_tests)

add_executable(wemu_remote_protocol_tests tests/RemoteProtocolTest.cpp)
target_include_directories(wemu_remote_protocol_tests PRIVATE ../core/src src/remote)
target_link_libraries(wemu_remote_protocol_tests PRIVATE Qt6::Core gtest_main)
add_test(NAME wemu_remote_protocol_tests COMMAND wemu_remote_protocol_tests)

add_executable(wemu_controller_mapping_tests tests/ControllerMappingTest.cpp)
target_include_directories(wemu_controller_mapping_tests PRIVATE src/input)
target_link_libraries(wemu_controller_mapping_tests PRIVATE Qt6::Core gtest_main)
add_test(NAME wemu_controller_mapping_tests COMMAND wemu_controller_mapping_tests)

add_executable(wemu_menu_mixer_tests tests/MenuMixerTest.cpp src/audio/MenuMixer.cpp src/audio/SpectrumAnalyzer.cpp)
target_include_directories(wemu_menu_mixer_tests PRIVATE src/audio)
target_link_libraries(wemu_menu_mixer_tests PRIVATE gtest_main)
add_test(NAME wemu_menu_mixer_tests COMMAND wemu_menu_mixer_tests)

add_executable(wemu_app_preferences_tests tests/AppPreferencesTest.cpp src/settings/AppPreferences.cpp src/settings/AppPreferences.hpp)
target_include_directories(wemu_app_preferences_tests PRIVATE src/settings)
target_link_libraries(wemu_app_preferences_tests PRIVATE Qt6::Core gtest)
add_test(NAME wemu_app_preferences_tests COMMAND wemu_app_preferences_tests)

if(APPLE)
    add_executable(wemu_frame_generator_tests tests/FrameGeneratorTest.cpp src/gfx/MetalFrameGenerator.mm)
    target_include_directories(wemu_frame_generator_tests PRIVATE src/gfx)
    target_link_libraries(wemu_frame_generator_tests PRIVATE Qt6::Core Qt6::Gui gtest_main "-framework CoreMedia" "-framework CoreVideo"
                          "-framework Metal" "-framework VideoToolbox")
    qt_add_resources(wemu_frame_generator_tests shaders PREFIX "/shaders" BASE src/gfx FILES src/gfx/FrameGenerator.metal)
    add_test(NAME wemu_frame_generator_tests COMMAND wemu_frame_generator_tests)

    # With a generator of its own
    add_executable(wemu_motion_smoother_tests tests/MotionSmootherTest.cpp src/emulator/MotionSmoother.cpp src/emulator/MotionSmoother.hpp)
    target_include_directories(wemu_motion_smoother_tests PRIVATE src/emulator src/gfx)
    target_link_libraries(wemu_motion_smoother_tests PRIVATE Qt6::Core Qt6::Gui gtest)
    add_test(NAME wemu_motion_smoother_tests COMMAND wemu_motion_smoother_tests)
endif()

add_executable(wemu_app_language_tests tests/AppLanguageTest.cpp src/i18n/AppLanguage.cpp src/i18n/AppLanguage.hpp)
target_include_directories(wemu_app_language_tests PRIVATE src/i18n)
target_link_libraries(wemu_app_language_tests PRIVATE Qt6::Core gtest)
add_test(NAME wemu_app_language_tests COMMAND wemu_app_language_tests)

add_executable(wemu_preview_frames_tests tests/PreviewFramesTest.cpp src/preview/PreviewFrames.hpp)
target_include_directories(wemu_preview_frames_tests PRIVATE src/preview)
target_link_libraries(wemu_preview_frames_tests PRIVATE Qt6::Gui gtest_main)
add_test(NAME wemu_preview_frames_tests COMMAND wemu_preview_frames_tests)

add_executable(wemu_player_seats_tests tests/PlayerSeatsTest.cpp src/input/PlayerSeats.cpp src/input/PlayerSeats.hpp)
target_include_directories(wemu_player_seats_tests PRIVATE src/input)
target_link_libraries(wemu_player_seats_tests PRIVATE Qt6::Core gtest_main)
add_test(NAME wemu_player_seats_tests COMMAND wemu_player_seats_tests)
add_executable(wemu_input_profile_tests tests/InputProfileManagerTest.cpp src/input/InputProfileManager.cpp src/input/InputProfileManager.hpp)
target_include_directories(wemu_input_profile_tests PRIVATE src/input)
target_link_libraries(wemu_input_profile_tests PRIVATE Qt6::Core gtest_main)
add_test(NAME wemu_input_profile_tests COMMAND wemu_input_profile_tests)

add_executable(wemu_menu_key_bridge_tests tests/MenuKeyBridgeTest.cpp src/input/MenuKeyBridge.cpp src/input/MenuKeyBridge.hpp)
target_include_directories(wemu_menu_key_bridge_tests PRIVATE src/input)
find_package(Qt6 REQUIRED COMPONENTS Test)
target_link_libraries(wemu_menu_key_bridge_tests PRIVATE Qt6::Core Qt6::Gui Qt6::Test gtest)
add_test(NAME wemu_menu_key_bridge_tests COMMAND wemu_menu_key_bridge_tests)

add_executable(wemu_session_lifecycle_tests tests/SessionLifecycleTest.cpp src/emulator/EmulatorLauncher.cpp)
target_include_directories(wemu_session_lifecycle_tests PRIVATE src/emulator src/input ../core/src)
target_compile_definitions(wemu_session_lifecycle_tests PRIVATE WEMU_CORE_BINARY="$<TARGET_FILE:wemu>")
if(WEMU_ENABLE_LLVM)
    target_compile_definitions(wemu_session_lifecycle_tests PRIVATE WEMU_GUI_HAS_LLVM=1)
endif()
if("WEMU_HAS_X64_JIT=1" IN_LIST wemu_core_features)
    target_compile_definitions(wemu_session_lifecycle_tests PRIVATE WEMU_GUI_HAS_X64_JIT=1)
endif()
if("WEMU_HAS_ARM64_JIT=1" IN_LIST wemu_core_features)
    target_compile_definitions(wemu_session_lifecycle_tests PRIVATE WEMU_GUI_HAS_ARM64_JIT=1)
endif()
target_link_libraries(wemu_session_lifecycle_tests PRIVATE Qt6::Core Qt6::Gui Qt6::Network gtest)
add_dependencies(wemu_session_lifecycle_tests wemu)
add_test(NAME wemu_session_lifecycle_tests COMMAND wemu_session_lifecycle_tests)
set_tests_properties(wemu_session_lifecycle_tests PROPERTIES ENVIRONMENT
    "XDG_DATA_HOME=${CMAKE_CURRENT_BINARY_DIR}/session-test-data;XDG_CACHE_HOME=${CMAKE_CURRENT_BINARY_DIR}/session-test-cache")

# With a core of its own, a script the test writes.
add_executable(wemu_shader_preparer_tests tests/ShaderPreparerTest.cpp src/emulator/ShaderPreparer.cpp src/emulator/ShaderPreparer.hpp
               src/emulator/EmulatorLauncher.cpp src/library/TitleScanner.cpp src/library/TitleScanner.hpp)
target_include_directories(wemu_shader_preparer_tests PRIVATE src/emulator src/input src/library ../core/src)
target_compile_definitions(wemu_shader_preparer_tests PRIVATE WEMU_CORE_BINARY="${CMAKE_CURRENT_BINARY_DIR}/shader-preparer-core")
target_link_libraries(wemu_shader_preparer_tests PRIVATE Qt6::Core Qt6::Gui Qt6::Network Qt6::Test SDL2::SDL2 SDL2_image::SDL2_image gtest)
add_test(NAME wemu_shader_preparer_tests COMMAND wemu_shader_preparer_tests)

include(GNUInstallDirs)
install(TARGETS appgui
    BUNDLE DESTINATION .
    LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
    RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
)
