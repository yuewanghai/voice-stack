add_library(voice_delivery_contract INTERFACE)
target_include_directories(voice_delivery_contract INTERFACE
    ${CMAKE_CURRENT_SOURCE_DIR}/contract
)
target_link_libraries(voice_delivery_contract INTERFACE Qt6::Core)

add_library(voice_delivery_core STATIC
    core/delivery_router.h
    core/delivery_router.cpp
)
target_include_directories(voice_delivery_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/core
    ${CMAKE_CURRENT_SOURCE_DIR}/contract
)
target_link_libraries(voice_delivery_core PUBLIC
    voice_delivery_contract
    Qt6::Core
)
target_compile_features(voice_delivery_core PUBLIC cxx_std_20)

add_library(voice_delivery_qt STATIC
    qt/clipboard_sink.h
    qt/clipboard_sink.cpp
)
target_include_directories(voice_delivery_qt PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/qt
    ${CMAKE_CURRENT_SOURCE_DIR}/contract
)
target_link_libraries(voice_delivery_qt PUBLIC
    voice_delivery_core
    Qt6::Gui
)
target_compile_features(voice_delivery_qt PUBLIC cxx_std_20)

option(VOICE_DELIVERY_WITH_ATSPI "Build the optional AT-SPI sink" ON)
if(VOICE_DELIVERY_WITH_ATSPI)
    add_library(voice_delivery_atspi STATIC
        atspi/atspi_bridge.h
        atspi/atspi_sink.h
        atspi/atspi_sink.cpp
        atspi/libatspi_bridge.cpp
    )
    target_include_directories(voice_delivery_atspi PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/atspi
        ${CMAKE_CURRENT_SOURCE_DIR}/contract
    )
    target_link_libraries(voice_delivery_atspi PUBLIC
        voice_delivery_core
        Qt6::Core
    )
    target_compile_features(voice_delivery_atspi PUBLIC cxx_std_20)

    add_executable(voice-delivery-atspi-tests tests/atspi_sink_test.cpp)
    target_link_libraries(voice-delivery-atspi-tests PRIVATE
        voice_delivery_atspi
        Qt6::Test
    )
    add_test(NAME voice-delivery-atspi-tests COMMAND voice-delivery-atspi-tests)
endif()

option(VOICE_DELIVERY_WITH_COMPOSITOR "Build the optional compositor/xdotool sink" ON)
if(VOICE_DELIVERY_WITH_COMPOSITOR)
    add_library(voice_delivery_compositor STATIC
        compositor/compositor_backend.h
        compositor/compositor_sink.h
        compositor/compositor_sink.cpp
        compositor/command_compositor_backend.cpp
    )
    target_include_directories(voice_delivery_compositor PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/compositor
        ${CMAKE_CURRENT_SOURCE_DIR}/contract
    )
    target_link_libraries(voice_delivery_compositor PUBLIC
        voice_delivery_core
        Qt6::Core
    )
    target_compile_features(voice_delivery_compositor PUBLIC cxx_std_20)

    add_executable(voice-delivery-compositor-tests tests/compositor_sink_test.cpp)
    target_link_libraries(voice-delivery-compositor-tests PRIVATE
        voice_delivery_compositor
        Qt6::Test
    )
    add_test(NAME voice-delivery-compositor-tests COMMAND voice-delivery-compositor-tests)
endif()

add_executable(voice-delivery-contract-compile-test tests/contract_compile_test.cpp)
target_link_libraries(voice-delivery-contract-compile-test PRIVATE
    voice_delivery_contract
    Qt6::Core
)
add_test(NAME voice-delivery-contract-compile-test
         COMMAND voice-delivery-contract-compile-test)

add_executable(voice-delivery-core-tests tests/delivery_core_test.cpp)
target_link_libraries(voice-delivery-core-tests PRIVATE
    voice_delivery_core
    Qt6::Test
)
add_test(NAME voice-delivery-core-tests COMMAND voice-delivery-core-tests)

add_executable(voice-delivery-clipboard-tests tests/clipboard_sink_test.cpp)
target_link_libraries(voice-delivery-clipboard-tests PRIVATE
    voice_delivery_qt
    Qt6::Test
)
add_test(NAME voice-delivery-clipboard-tests COMMAND voice-delivery-clipboard-tests)
