find_package(Qt6 6.5 REQUIRED COMPONENTS Quick QuickControls2)

qt_standard_project_setup(REQUIRES 6.5)

qt_add_executable(tide_settings main.cpp)

set(TIDE_SETTINGS_QML
        qml/Main.qml
        qml/Theme.qml
        qml/IslandPage.qml
        qml/GeneralPage.qml
        qml/SettingsPage.qml
        qml/SettingsSection.qml
        qml/SettingRow.qml
        qml/Segmented.qml
        qml/ToggleSwitch.qml
        qml/FieldInput.qml
        qml/PathInput.qml
        qml/NumberField.qml
        qml/CustomItemsEditor.qml
        qml/ShortcutsPage.qml
        qml/ShortcutInput.qml
        qml/TodoPage.qml
        qml/TodoRow.qml
)

foreach(file IN LISTS TIDE_SETTINGS_QML)
    get_filename_component(name ${file} NAME)
    set_source_files_properties(${file} PROPERTIES QT_RESOURCE_ALIAS ${name})
endforeach()
set_source_files_properties(qml/Theme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)

qt_add_qml_module(tide_settings
        URI TideSettings
        VERSION 1.0
        QML_FILES ${TIDE_SETTINGS_QML}
        SOURCES config_store.hpp config_store.cpp todo_store.hpp todo_store.cpp
        RESOURCES fonts/Lora-Regular.ttf
)

target_include_directories(tide_settings PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_definitions(tide_settings PRIVATE TIDE_RESOURCE_DIR="${TIDE_INSTALL_RESOURCE_DIR}")
target_link_libraries(tide_settings PRIVATE Qt6::Quick Qt6::QuickControls2 tide_config tide_platform tide_wminfo_detect)

set_target_properties(tide_settings PROPERTIES OUTPUT_NAME tide-island-new-settings)
install(TARGETS tide_settings RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
install(FILES tide-island-new-settings.desktop DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES tide-island-new-settings.png DESTINATION ${CMAKE_INSTALL_DATADIR}/icons/hicolor/512x512/apps)
