qt_add_library(StellariaStyleKit STATIC)
set_source_files_properties(StellariaTheme.qml PROPERTIES QT_QML_SINGLETON_TYPE TRUE)
qt_add_qml_module(StellariaStyleKit
    URI Stellaria.StyleKit VERSION 1.0
    OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Stellaria/StyleKit"
    QML_FILES
        StellariaTheme.qml StellariaPageHeader.qml StellariaIcon.qml StellariaScrollBar.qml
        StellariaGlassPanel.qml StellariaPointerField.qml StellariaButtonFeedback.qml StellariaButton.qml StellariaSegmented.qml
        StellariaSlider.qml StellariaTextField.qml StellariaToggle.qml
        StellariaDropZone.qml StellariaVoiceCard.qml)
target_link_libraries(StellariaStyleKit PUBLIC Qt6::Quick Qt6::QuickControls2)
