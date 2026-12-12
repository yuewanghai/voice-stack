cmake_minimum_required(VERSION 3.21)
project(voice_ui LANGUAGES CXX)

# 设置页显示用户实际安装的包版本；产品版本从仓库根 VERSION 读取。
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/../../VERSION" VOICE_STACK_VERSION_FILE)
string(REGEX MATCH "product_version=([^\n\r]+)" _voice_stack_version_match
       "${VOICE_STACK_VERSION_FILE}")
set(VOICE_STACK_PRODUCT_VERSION "${CMAKE_MATCH_1}")
if(NOT VOICE_STACK_PRODUCT_VERSION)
    set(VOICE_STACK_PRODUCT_VERSION "dev")
endif()
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/../../debian/changelog"
     VOICE_STACK_CHANGELOG_LINE LIMIT_COUNT 1)
string(REGEX MATCH "^voice-stack \\(([^)]+)\\)" _voice_stack_changelog_match
       "${VOICE_STACK_CHANGELOG_LINE}")
set(VOICE_STACK_PACKAGE_VERSION "${CMAKE_MATCH_1}")
if(NOT VOICE_STACK_PACKAGE_VERSION)
    set(VOICE_STACK_PACKAGE_VERSION "${VOICE_STACK_PRODUCT_VERSION}")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network DBus Qml Quick Widgets Test)

option(VOICE_UI_WITH_KEYRING "使用 libsecret / Secret Service 保存 API Key" ON)
set(VOICE_UI_HAVE_LIBSECRET 0)
if(VOICE_UI_WITH_KEYRING)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(LIBSECRET QUIET IMPORTED_TARGET libsecret-1)
        if(LIBSECRET_FOUND)
            set(VOICE_UI_HAVE_LIBSECRET 1)
        endif()
    endif()
endif()

qt_standard_project_setup()
# 本项目没有 .ui 文件；但 broker_protocol.h 里的 "ui_contract.h"
# 会被 AUTOUIC 误判成 contract.ui 的 include。显式关闭 AUTOUIC。
set(CMAKE_AUTOUIC OFF)

enable_testing()

add_subdirectory(${CMAKE_CURRENT_SOURCE_DIR}/../delivery
                 ${CMAKE_CURRENT_BINARY_DIR}/delivery)

add_library(voice_ui_core STATIC
    include/ui_contract.h
    include/voice_backend.h
    include/text_delivery.h
    controller/ui_contract.cpp
    controller/mock_backend.h
    controller/mock_backend.cpp
    controller/mock_text_delivery.h
    controller/mock_text_delivery.cpp
    controller/session_snapshot.h
    controller/session_snapshot.cpp
    controller/asr_snapshot_router.h
    controller/asr_snapshot_router.cpp
    controller/asr_slot_pool.h
    controller/asr_slot_pool.cpp
    controller/provisional_state.h
    controller/provisional_state.cpp
    controller/session_target_state.h
    controller/session_target_state.cpp
    controller/ordered_delivery_queue.h
    controller/ordered_delivery_queue.cpp
    controller/session_core.h
    controller/session_core.cpp
    controller/session_core_delivery.cpp
    controller/session_core_view.cpp
    controller/probe.h
    controller/stats_json_reader.h
    controller/threaded_text_delivery.h
    controller/threaded_text_delivery.cpp
    delivery/protocol_sink.h
    delivery/protocol_sink.cpp
    delivery/router_text_delivery.h
    delivery/router_text_delivery.cpp
    controller/voice_session_controller.h
    controller/voice_session_controller.cpp
    broker/broker_protocol.h
    broker/broker_protocol.cpp
    broker/target_broker_server.h
    broker/target_broker_server.cpp
    broker/broker_text_delivery.h
    broker/broker_text_delivery.cpp
)
target_include_directories(voice_ui_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/controller
    ${CMAKE_CURRENT_SOURCE_DIR}/broker
    ${CMAKE_CURRENT_SOURCE_DIR}/delivery
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(voice_ui_core PUBLIC Qt6::Core Qt6::Gui Qt6::Network Qt6::DBus voice_delivery_core)

add_library(voice_secret STATIC
    secret/secret_store.cpp
    secret/secret_store.h
)
target_include_directories(voice_secret PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/secret)
target_link_libraries(voice_secret PUBLIC Qt6::Core)
target_compile_definitions(voice_secret PUBLIC VOICE_UI_HAVE_LIBSECRET=${VOICE_UI_HAVE_LIBSECRET})
if(VOICE_UI_HAVE_LIBSECRET)
    target_link_libraries(voice_secret PUBLIC PkgConfig::LIBSECRET)
endif()

add_executable(voice-ui app/main.cpp app/tray_icon.cpp)
target_include_directories(voice-ui PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/app)
target_link_libraries(voice-ui PRIVATE
    voice_ui_core
    voice_secret
    voice_delivery_core
    voice_delivery_qt
    Qt6::Qml
    Qt6::Quick
    Qt6::Widgets
)
if(UNIX AND NOT APPLE)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(XCB QUIET xcb)
        if(XCB_FOUND)
            target_link_libraries(voice-ui PRIVATE ${XCB_LIBRARIES})
            target_include_directories(voice-ui PRIVATE ${XCB_INCLUDE_DIRS})
            target_compile_definitions(voice-ui PRIVATE VOICE_UI_HAVE_XCB=1)
        endif()
    endif()
endif()
# 安装后真实二进制放在 <prefix>/lib/voice-stack，公开入口是 <prefix>/bin/voice-stack-ui。
# RUNPATH 用 $ORIGIN 定位同目录的私有 Rust 运行库，不能把构建树绝对路径带进包。
set_target_properties(voice-ui PROPERTIES
    INSTALL_RPATH "$ORIGIN"
)
install(TARGETS voice-ui RUNTIME DESTINATION lib/voice-stack COMPONENT ui)
if(TARGET voice_delivery_atspi)
    target_link_libraries(voice-ui PRIVATE voice_delivery_atspi)
    target_compile_definitions(voice-ui PRIVATE VOICE_UI_HAVE_ATSPI=1)
endif()
if(TARGET voice_delivery_compositor)
    target_link_libraries(voice-ui PRIVATE voice_delivery_compositor)
    target_compile_definitions(voice-ui PRIVATE VOICE_UI_HAVE_COMPOSITOR=1)
endif()

qt_add_resources(voice-ui "voice_ui_qml"
    PREFIX "/"
    FILES
        qml/Main.qml
        qml/Theme.js
        qml/Capsule.qml
        qml/TailText.qml
        qml/CapsuleClassic.qml
        qml/CapsuleRibbon.qml
        qml/CapsuleAurora.qml
)

add_executable(voice-stack-settings
    app/settings_main.cpp
    settings/settings_controller.cpp
    settings/settings_hotkey_rules.cpp
)
target_include_directories(voice-stack-settings PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/settings
)
target_link_libraries(voice-stack-settings PRIVATE
    voice_secret
    Qt6::Core
    Qt6::Gui
    Qt6::Network
    Qt6::Qml
    Qt6::Quick
)
target_compile_definitions(voice-stack-settings PRIVATE
    VOICE_STACK_PACKAGE_VERSION="${VOICE_STACK_PACKAGE_VERSION}"
    VOICE_STACK_PRODUCT_VERSION="${VOICE_STACK_PRODUCT_VERSION}"
)
set_target_properties(voice-stack-settings PROPERTIES
    INSTALL_RPATH "$ORIGIN/../lib"
)
install(TARGETS voice-stack-settings RUNTIME DESTINATION bin COMPONENT ui)

add_executable(voice-stack-keyring app/keyring_main.cpp)
target_link_libraries(voice-stack-keyring PRIVATE voice_secret Qt6::Core)
install(TARGETS voice-stack-keyring RUNTIME DESTINATION bin COMPONENT ui)

qt_add_resources(voice-stack-settings "settings_qml"
    PREFIX "/"
    FILES
        qml/Settings.qml
        qml/Theme.js
        qml/SettingsField.qml
        qml/SettingsHotkeyField.qml
        qml/SettingsButton.qml
        qml/SettingsNavTab.qml
        qml/SettingsGroup.qml
        qml/SettingsRow.qml
        qml/SettingsIcon.qml
        qml/SettingsSwitch.qml
        qml/SettingsCapsulePreview.qml
)

add_executable(voice-stack-settings-tests tests/settings_controller_test.cpp settings/settings_controller.cpp settings/settings_hotkey_rules.cpp)
target_include_directories(voice-stack-settings-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/settings)
target_link_libraries(voice-stack-settings-tests PRIVATE voice_secret Qt6::Core Qt6::Test)
target_compile_definitions(voice-stack-settings-tests PRIVATE
    VOICE_STACK_PACKAGE_VERSION="${VOICE_STACK_PACKAGE_VERSION}"
    VOICE_STACK_PRODUCT_VERSION="${VOICE_STACK_PRODUCT_VERSION}"
)
add_test(NAME voice-stack-settings-tests COMMAND voice-stack-settings-tests)

add_executable(voice-stack-hotkey-rules-tests tests/settings_hotkey_rules_test.cpp settings/settings_hotkey_rules.cpp)
target_include_directories(voice-stack-hotkey-rules-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/settings)
target_link_libraries(voice-stack-hotkey-rules-tests PRIVATE Qt6::Core Qt6::Test)
add_test(NAME voice-stack-hotkey-rules-tests COMMAND voice-stack-hotkey-rules-tests)

add_executable(voice-ui-tests tests/ui_contract_test.cpp)
target_link_libraries(voice-ui-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-tests COMMAND voice-ui-tests)

add_executable(voice-ui-broker-tests tests/broker_test.cpp)
target_link_libraries(voice-ui-broker-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-broker-tests COMMAND voice-ui-broker-tests)
set_tests_properties(voice-ui-broker-tests PROPERTIES TIMEOUT 90)

add_executable(voice-ui-stats-tests tests/stats_json_reader_test.cpp)
target_link_libraries(voice-ui-stats-tests PRIVATE Qt6::Core Qt6::Test)
target_include_directories(voice-ui-stats-tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/controller)
add_test(NAME voice-ui-stats-tests COMMAND voice-ui-stats-tests)

add_executable(voice-ui-snapshot-tests tests/snapshot_test.cpp)
target_link_libraries(voice-ui-snapshot-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-snapshot-tests COMMAND voice-ui-snapshot-tests)

add_executable(voice-ui-asr-snapshot-router-tests tests/asr_snapshot_router_test.cpp)
target_link_libraries(voice-ui-asr-snapshot-router-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-asr-snapshot-router-tests COMMAND voice-ui-asr-snapshot-router-tests)

add_executable(voice-ui-provisional-state-tests tests/provisional_state_test.cpp)
target_link_libraries(voice-ui-provisional-state-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-provisional-state-tests COMMAND voice-ui-provisional-state-tests)

add_executable(voice-ui-session-target-tests tests/session_target_state_test.cpp)
target_link_libraries(voice-ui-session-target-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-session-target-tests COMMAND voice-ui-session-target-tests)

add_executable(voice-ui-control-thread-tests tests/control_thread_test.cpp)
target_link_libraries(voice-ui-control-thread-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-control-thread-tests COMMAND voice-ui-control-thread-tests)

add_executable(voice-ui-ordered-delivery-tests tests/ordered_delivery_queue_test.cpp)
target_link_libraries(voice-ui-ordered-delivery-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-ordered-delivery-tests COMMAND voice-ui-ordered-delivery-tests)

add_executable(voice-ui-delivery-router-tests tests/router_text_delivery_test.cpp)
target_link_libraries(voice-ui-delivery-router-tests PRIVATE
    voice_ui_core
    voice_delivery_core
    voice_delivery_qt
    Qt6::Test
)
add_test(NAME voice-ui-delivery-router-tests COMMAND voice-ui-delivery-router-tests)

option(VOICE_UI_WITH_FCITX5_ADDON "Build the Fcitx5 target broker addon" ON)
if(VOICE_UI_WITH_FCITX5_ADDON)
    find_package(Fcitx5Core REQUIRED)
    find_package(X11 QUIET)

    add_library(voicebroker MODULE
        fcitx5/voice_broker_addon.cpp
        fcitx5/voice_hotkey.h
        fcitx5/voice_hotkey.cpp
        broker/broker_protocol.h
        broker/broker_protocol.cpp
        include/ui_contract.h
        controller/ui_contract.cpp
    )
    target_include_directories(voicebroker PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/controller
        ${CMAKE_CURRENT_SOURCE_DIR}/broker
        ${CMAKE_CURRENT_SOURCE_DIR}/fcitx5
        ${CMAKE_CURRENT_SOURCE_DIR}
    )
    target_link_libraries(voicebroker PRIVATE Fcitx5::Core Qt6::Core)
    if(X11_FOUND)
        target_link_libraries(voicebroker PRIVATE X11::X11)
        target_compile_definitions(voicebroker PRIVATE VOICE_HAVE_X11=1)
    endif()
    target_compile_features(voicebroker PRIVATE cxx_std_20)
    install(TARGETS voicebroker LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/fcitx5 COMPONENT addon)
    install(FILES fcitx5/voicebroker.conf DESTINATION share/fcitx5/addon COMPONENT addon)

    add_executable(voice-ui-hotkey-tests
        tests/voice_hotkey_test.cpp
        fcitx5/voice_hotkey.cpp
    )
    target_include_directories(voice-ui-hotkey-tests PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/fcitx5
    )
    target_link_libraries(voice-ui-hotkey-tests PRIVATE Fcitx5::Core Qt6::Test)
    add_test(NAME voice-ui-hotkey-tests COMMAND voice-ui-hotkey-tests)
endif()

option(VOICE_UI_WITH_REAL_BACKEND "Link the real ASR/capture C ABI into voice-ui" ON)
if(VOICE_UI_WITH_REAL_BACKEND)
    find_library(QWEN_ASR_LIB NAMES qwen_asr
        PATHS ${CMAKE_CURRENT_SOURCE_DIR}/../asr/target/abi4/release
              ${CMAKE_CURRENT_SOURCE_DIR}/../asr/target/release
        NO_DEFAULT_PATH)
    find_library(QWEN_CAPTURE_LIB NAMES qwen_capture
        PATHS ${CMAKE_CURRENT_SOURCE_DIR}/../capture/target/release
        NO_DEFAULT_PATH)

    if(QWEN_ASR_LIB AND QWEN_CAPTURE_LIB)
        target_sources(voice_ui_core PRIVATE
            controller/asr_capture_backend.h
            controller/asr_capture_backend.cpp
            controller/asr_capture_slots.cpp
        )
        target_include_directories(voice_ui_core PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/../asr/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../capture/include
        )
        target_compile_definitions(voice_ui_core PUBLIC VOICE_UI_HAS_REAL_BACKEND=1)
        target_link_libraries(voice_ui_core PUBLIC ${QWEN_ASR_LIB} ${QWEN_CAPTURE_LIB})
        set_target_properties(voice-ui PROPERTIES BUILD_RPATH
            "${CMAKE_CURRENT_SOURCE_DIR}/../asr/target/abi4/release;${CMAKE_CURRENT_SOURCE_DIR}/../capture/target/release")
        add_executable(voice-ui-provisional-tests tests/provisional_cancel_test.cpp)
        target_link_libraries(voice-ui-provisional-tests PRIVATE voice_ui_core Qt6::Test)
        set_target_properties(voice-ui-provisional-tests PROPERTIES
            BUILD_RPATH "${CMAKE_CURRENT_SOURCE_DIR}/../asr/target/abi4/release;${CMAKE_CURRENT_SOURCE_DIR}/../capture/target/release")
        add_test(NAME voice-ui-provisional-tests COMMAND voice-ui-provisional-tests)
        set_tests_properties(voice-ui-provisional-tests PROPERTIES TIMEOUT 30)
        message(STATUS "voice-ui: real backend enabled (${QWEN_ASR_LIB}, ${QWEN_CAPTURE_LIB})")
    else()
        message(WARNING "voice-ui: real backend requested but libqwen_asr/libqwen_capture not found")
    endif()
endif()
