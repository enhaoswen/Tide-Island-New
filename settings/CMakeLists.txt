find_package(Qt6 6.5 REQUIRED COMPONENTS Quick)

qt_standard_project_setup(REQUIRES 6.5)

qt_add_executable(tide_settings main.cpp)

set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE QT_RESOURCE_ALIAS Theme.qml)
set_source_files_properties(qml/Main.qml PROPERTIES QT_RESOURCE_ALIAS Main.qml)

qt_add_qml_module(tide_settings
        URI TideSettings
        VERSION 1.0
        QML_FILES qml/Main.qml qml/Theme.qml
        RESOURCES fonts/Lora-Regular.ttf
)

target_link_libraries(tide_settings PRIVATE Qt6::Quick)
