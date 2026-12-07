cmake_minimum_required(VERSION 3.21)
project(voice_ui LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_AUTOMOC ON)

find_package(Qt6 REQUIRED COMPONENTS Core Qml Quick Test)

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
    controller/voice_session_controller.h
    controller/voice_session_controller.cpp
)
target_include_directories(voice_ui_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/controller
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(voice_ui_core PUBLIC Qt6::Core)

add_executable(voice-ui app/main.cpp)
target_link_libraries(voice-ui PRIVATE voice_ui_core Qt6::Qml Qt6::Quick)

qt_add_resources(voice-ui "voice_ui_qml"
    PREFIX "/"
    FILES
        qml/Main.qml
        qml/Capsule.qml
)

enable_testing()
add_executable(voice-ui-tests tests/ui_contract_test.cpp)
target_link_libraries(voice-ui-tests PRIVATE voice_ui_core Qt6::Test)
add_test(NAME voice-ui-tests COMMAND voice-ui-tests)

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
