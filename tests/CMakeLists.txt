find_package(Qt6 ${QT_MIN_VERSION} REQUIRED COMPONENTS Test)

set(kdeconnect_libraries
    kdeconnectcore
    kdeconnectdbusinterfaces
    kdeconnectmodels
    kdeconnectsmshelper
    kdeconnectversion
    KF6::GuiAddons
    KF6::I18n
    KF6::Notifications
    Qt::DBus
    Qt::Network
    KF6::People
    Qt::Qml
    Qt::Test
)

ecm_add_test(notificationstest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
ecm_add_test(pluginloadtest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
ecm_add_test(sendfiletest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
target_sources(sendfiletest PRIVATE testdevice.cpp)
ecm_add_test(smshelpertest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
ecm_add_test(lanratelimittest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
ecm_add_test(lanipv6test.cpp LINK_LIBRARIES ${kdeconnect_libraries})
ecm_add_test(lantiebreaktest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
ecm_add_test(lancrossedconnectionstest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
target_sources(lancrossedconnectionstest PRIVATE ${CMAKE_SOURCE_DIR}/core/sslhelper.cpp)
ecm_qt_declare_logging_category(lancrossedconnectionstest
    HEADER kdeconnect_debug.h
    IDENTIFIER KDECONNECT_CORE CATEGORY_NAME kdeconnect.core)
if (NOT WIN32)
    ecm_add_test(mdnsnamecompressiontest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
endif()
ecm_add_test(mdnstest.cpp LINK_LIBRARIES ${kdeconnect_libraries})
if (BLUETOOTH_ENABLED)
    find_package(Qt6 ${QT_MIN_VERSION} REQUIRED COMPONENTS Bluetooth)
    # Builds its own copy of the multiplexer, using a fake QBluetoothSocket
    set(bluetooth_dir ${CMAKE_SOURCE_DIR}/core/backends/bluetooth)
    ecm_add_test(
        bluetoothmultiplexertest.cpp
        ${bluetooth_dir}/connectionmultiplexer.cpp
        ${bluetooth_dir}/multiplexchannel.cpp
        ${bluetooth_dir}/multiplexchannelstate.cpp
        TEST_NAME bluetoothmultiplexertest
        LINK_LIBRARIES ${kdeconnect_libraries} Qt::Bluetooth
    )
    target_include_directories(bluetoothmultiplexertest BEFORE PRIVATE bluetoothmock)
    ecm_qt_declare_logging_category(bluetoothmultiplexertest
        HEADER kdeconnect_debug.h
        IDENTIFIER KDECONNECT_CORE CATEGORY_NAME kdeconnect.core)
endif()

# Do not touch the clipboard of the running session (and avoid a KSystemClipboard deadlock on exit under Wayland)
set_tests_properties(notificationstest pluginloadtest PROPERTIES ENVIRONMENT "QT_QPA_PLATFORM=offscreen")
