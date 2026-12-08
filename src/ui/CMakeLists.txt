cmake_minimum_required(VERSION 3.21)
project(voice_ui LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Gui Network Qml Quick Test)

qt_standard_project_setup()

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
    controller/deferred_delivery_queue.h
    controller/deferred_delivery_queue.cpp
    controller/session_core.h
    controller/session_core.cpp
    controller/threaded_text_delivery.h
    controller/threaded_text_delivery.cpp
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
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(voice_ui_core PUBLIC Qt6::Core Qt6::Gui Qt6::Network)

add_executable(voice-ui app/main.cpp)
target_link_libraries(voice-ui PRIVATE voice_ui_core Qt6::Qml Qt6::Quick)

qt_add_resources(voice-ui "voice_ui_qml"
    PREFIX "/"
    FILES
        qml/Main.qml
        qml/Capsule.qml
        qml/CapsuleClassic.qml
        qml/CapsuleRibbon.qml
        qml/CapsuleAurora.qml
)

enable_testing()
add_executable(voice-ui-tests tests/ui_contract_test.cpp)
target_link_libraries(voice-ui-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-tests COMMAND voice-ui-tests)

add_executable(voice-ui-broker-tests tests/broker_test.cpp)
target_link_libraries(voice-ui-broker-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-broker-tests COMMAND voice-ui-broker-tests)

add_executable(voice-ui-snapshot-tests tests/snapshot_test.cpp)
target_link_libraries(voice-ui-snapshot-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-snapshot-tests COMMAND voice-ui-snapshot-tests)

add_executable(voice-ui-control-thread-tests tests/control_thread_test.cpp)
target_link_libraries(voice-ui-control-thread-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-control-thread-tests COMMAND voice-ui-control-thread-tests)

add_executable(voice-ui-deferred-queue-tests tests/deferred_delivery_queue_test.cpp)
target_link_libraries(voice-ui-deferred-queue-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-deferred-queue-tests COMMAND voice-ui-deferred-queue-tests)

option(VOICE_UI_WITH_FCITX5_ADDON "Build the Fcitx5 target broker addon" ON)
if(VOICE_UI_WITH_FCITX5_ADDON)
    find_package(Fcitx5Core REQUIRED)

    add_library(voicebroker MODULE
        fcitx5/voice_broker_addon.cpp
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
    target_compile_features(voicebroker PRIVATE cxx_std_20)
    install(TARGETS voicebroker LIBRARY DESTINATION lib/fcitx5)
    install(FILES fcitx5/voicebroker.conf DESTINATION share/fcitx5/addon)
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
        )
        target_include_directories(voice_ui_core PUBLIC
            ${CMAKE_CURRENT_SOURCE_DIR}/../asr/include
            ${CMAKE_CURRENT_SOURCE_DIR}/../capture/include
        )
        target_compile_definitions(voice_ui_core PUBLIC VOICE_UI_HAS_REAL_BACKEND=1)
        target_link_libraries(voice_ui_core PUBLIC ${QWEN_ASR_LIB} ${QWEN_CAPTURE_LIB})
        set_target_properties(voice-ui PROPERTIES BUILD_RPATH
            "${CMAKE_CURRENT_SOURCE_DIR}/../asr/target/abi4/release;${CMAKE_CURRENT_SOURCE_DIR}/../capture/target/release")
        message(STATUS "voice-ui: real backend enabled (${QWEN_ASR_LIB}, ${QWEN_CAPTURE_LIB})")
    else()
        message(WARNING "voice-ui: real backend requested but libqwen_asr/libqwen_capture not found")
    endif()
endif()
