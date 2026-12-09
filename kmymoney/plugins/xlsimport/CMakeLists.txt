# patch the version with the version defined in the build system
configure_file(${CMAKE_CURRENT_SOURCE_DIR}/xlsimporter.json.cmake ${CMAKE_CURRENT_BINARY_DIR}/xlsimporter.json @ONLY)

########### next target ###############

set(xlsimporter_PART_SRCS
  xlsimporter.cpp
  xlsimportdialog.cpp
  bankstatementparser.cpp
  spreadsheetreader.cpp
)

qt_add_resources(xlsimporter_PART_SRCS xlsimporter.qrc)

kmymoney_add_plugin(xlsimporter SOURCES ${xlsimporter_PART_SRCS})

target_link_libraries(xlsimporter
  kmm_mymoney
  kmm_plugin
  Qt::Widgets
  KF${QT_MAJOR_VERSION}::Archive
  KF${QT_MAJOR_VERSION}::I18n
  KF${QT_MAJOR_VERSION}::WidgetsAddons
  KF${QT_MAJOR_VERSION}::XmlGui
  KF${QT_MAJOR_VERSION}::ConfigCore
)
