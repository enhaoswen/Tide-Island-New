find_package(Qt6 6.5 REQUIRED COMPONENTS Quick)

qt_standard_project_setup(REQUIRES 6.5)

qt_add_executable(tide_settings main.cpp)

qt_add_qml_module(tide_settings
        URI TideSettings
        VERSION 1.0
        QML_FILES qml/Main.qml
)

target_link_libraries(tide_settings PRIVATE Qt6::Quick)
