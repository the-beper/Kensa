# SPDX-FileCopyrightText: 2026 Kensa contributors
# SPDX-License-Identifier: GPL-3.0-or-later
# KDE Frameworks 6.32's own minimum
cmake_minimum_required(VERSION 3.30)
project(kensa VERSION 0.0.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_AUTOMOC ON)

find_package(ECM 6.32.0 REQUIRED NO_MODULE)
set(CMAKE_MODULE_PATH ${ECM_MODULE_PATH})
include(KDEInstallDirs6)
include(KDECMakeSettings)
include(KDECompilerSettings NO_POLICY_SCOPE)

# The minimums are what the KDE runtime 6.11 ships; they rise when a feature needs a newer release
find_package(Qt6 6.11 REQUIRED COMPONENTS Core Gui Widgets Quick Qml QuickControls2 DBus Network Protobuf)
find_package(KF6 6.32 REQUIRED COMPONENTS CoreAddons I18n DBusAddons IconThemes Kirigami)
# The QML modules the pages import and the org.kde.desktop style main.cpp selects are not linked, so only this check tells a missing one before the first start; no minimum versions, since ECM looks for kde-qmlmodule.version only under this project's install prefix and the runtime's modules are elsewhere
include(ECMFindQmlModule)
foreach(module QtQuick QtQuick.Controls QtQuick.Layouts QtQuick.Templates org.kde.kirigami org.kde.coreaddons org.kde.ki18n org.kde.desktop)
    ecm_find_qmlmodule(${module} REQUIRED)
    if(NOT ${module}-QMLModule_FOUND)
        message(FATAL_ERROR "QML module ${module} not found")
    endif()
endforeach()
qt_standard_project_setup(REQUIRES 6.11)
# The QML files are flattened with resource aliases, so there is no extra directory whose qmldir the new behaviour of this policy would generate; set after the setup call, which turns on the policies of the Qt it requires
qt_policy(SET QTP0004 OLD)

# The classes of protocol/kensa.proto (QtProtobuf, from the SDK's protoc and qtprotobufgen), the store that applies samples to a flat row table, and the frame helpers: the helper's contract, which the link to it and the tests share
qt_add_library(kensa_protocol STATIC
    src/protocol/Frame.cpp
    src/protocol/Frame.h
    src/protocol/SampleStore.cpp
    src/protocol/SampleStore.h
    src/protocol/ProtobufApply.cpp
    src/protocol/ProtobufApply.h
)
qt_add_protobuf(kensa_protocol PROTO_FILES protocol/kensa.proto)
# The schema id, the FNV-1a 64 of the bytes of the schema file, as a constexpr value in a generated header; an edit of the file reconfigures
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/protocol/kensa.proto)
file(READ ${CMAKE_CURRENT_SOURCE_DIR}/protocol/kensa.proto KENSA_PROTO_HEX HEX)
string(REGEX REPLACE "([0-9a-f][0-9a-f])" "0x\\1," KENSA_PROTO_BYTES "${KENSA_PROTO_HEX}")
configure_file(src/protocol/SchemaId.h.in ${CMAKE_CURRENT_BINARY_DIR}/generated/protocol/SchemaId.h @ONLY)
target_include_directories(kensa_protocol PUBLIC src ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(kensa_protocol PUBLIC Qt6::Core Qt6::Protobuf)

# The start and supervision of the helper, which knows nothing of QML
set(KENSA_HELPER_PATH "/app/libexec/kensa-helper" CACHE STRING "Where the Flatpak installs kensa-helper, as seen in the sandbox")
qt_add_library(kensa_core STATIC
    src/core/FlatpakInfo.cpp
    src/core/HelperClient.cpp
    src/core/HelperRun.cpp
    src/core/HistoryStore.cpp
    src/core/HostCall.cpp
    src/core/HostLauncher.cpp
    src/core/SystemTotals.cpp
)
target_include_directories(kensa_core PUBLIC src)
target_link_libraries(kensa_core PUBLIC kensa_protocol Qt6::Core Qt6::DBus Qt6::Network)
target_compile_definitions(kensa_core PRIVATE KENSA_VERSION="${PROJECT_VERSION}" KENSA_HELPER_PATH="${KENSA_HELPER_PATH}")

# The QML module lives in a static library of its own so that the UI tests can import it like the application does
foreach(page Main MessageBox)
    set_source_files_properties(src/qml/${page}.qml PROPERTIES QT_RESOURCE_ALIAS ${page}.qml)
endforeach()
qt_add_library(kensa_ui STATIC)
qt_add_qml_module(kensa_ui
    URI org.kde.kensa
    VERSION 1.0
    # The import path of the build tree is its root: Qt wants the module's own folder to end in its URI
    OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR}/org/kde/kensa
    SOURCES
        src/ui/HistoryGeometry.cpp
        src/ui/HistoryGraph.cpp
        src/ui/HistoryQml.h
        src/ui/HostLauncherQml.h
        src/ui/ReturnPressesButtons.cpp
        src/ui/ReturnPressesButtons.h
        src/ui/SystemTotalsQml.h
    QML_FILES
        src/qml/Main.qml
        src/qml/MessageBox.qml
)
# qmltyperegistrar includes the headers of the module's types by their file name
target_include_directories(kensa_ui PRIVATE src/ui)
target_link_libraries(kensa_ui PUBLIC
    kensa_core
    Qt6::Gui Qt6::Quick Qt6::Qml Qt6::QuickControls2
    KF6::I18n KF6::I18nQml
)
# Qt's helper object targets (qtprotoreg, ui_resources_N, uiplugin_init) copy their parent's <target>_autogen/include but do not depend on its autogen step, so on a fresh tree they can compile before AUTOMOC creates it and -Wmissing-include-dirs (KDECompilerSettings) warns; single-config generators only, Ninja Multi-Config names the folder include_<Config>
foreach(autogen_target kensa_protocol kensa_ui kensa_uiplugin)
    file(MAKE_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR}/${autogen_target}_autogen/include)
endforeach()

# The prototype pages of the process tree and of the graph of many series, their models and the fake feed that the hidden --prototype option opens: for development and the tests, off in the Flatpak
option(KENSA_PROTOTYPES "Build the prototype pages, their models and the fake feed" ON)
if(KENSA_PROTOTYPES)
    target_sources(kensa_ui PRIVATE
        src/core/AppTreeModel.cpp
        src/core/FakeProcessSource.cpp
        src/core/ProcessStore.cpp
        src/core/SortProxy.cpp
        src/ui/PrototypeFeed.cpp
        src/ui/PrototypeQml.h
    )
    foreach(page ProcessesPage GraphsPage)
        set_source_files_properties(src/qml/${page}.qml PROPERTIES QT_RESOURCE_ALIAS ${page}.qml)
    endforeach()
    qt_target_qml_sources(kensa_ui QML_FILES
        src/qml/ProcessesPage.qml
        src/qml/GraphsPage.qml
    )
endif()

add_executable(kensa src/main.cpp)
target_link_libraries(kensa PRIVATE
    kensa_core kensa_ui kensa_uiplugin
    Qt6::Core Qt6::Gui Qt6::Widgets Qt6::Quick Qt6::Qml Qt6::QuickControls2 Qt6::DBus
    KF6::CoreAddons KF6::I18n KF6::I18nQml KF6::DBusAddons KF6::IconThemes
)
target_compile_definitions(kensa PRIVATE KENSA_VERSION="${PROJECT_VERSION}" TRANSLATION_DOMAIN="kensa")
if(KENSA_PROTOTYPES)
    target_compile_definitions(kensa PRIVATE KENSA_PROTOTYPES)
endif()

# po/ is flat (<language>.po), while ki18n_install expects <language>/<domain>.po and would install the catalogs under the wrong names: compile each one to <locale>/<language>/LC_MESSAGES/kensa.mo instead
find_package(Gettext REQUIRED)
# A language added to po/LINGUAS reconfigures the build; blank lines are not languages
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS po/LINGUAS)
file(STRINGS "${CMAKE_CURRENT_SOURCE_DIR}/po/LINGUAS" KENSA_LANGUAGES REGEX "[^ \t]")
set(KENSA_MO_FILES)
foreach(language IN LISTS KENSA_LANGUAGES)
    set(po_file "${CMAKE_CURRENT_SOURCE_DIR}/po/${language}.po")
    set(mo_file "${CMAKE_CURRENT_BINARY_DIR}/locale/${language}/LC_MESSAGES/kensa.mo")
    add_custom_command(
        OUTPUT "${mo_file}"
        COMMAND ${CMAKE_COMMAND} -E make_directory "${CMAKE_CURRENT_BINARY_DIR}/locale/${language}/LC_MESSAGES"
        COMMAND ${GETTEXT_MSGFMT_EXECUTABLE} -c -o "${mo_file}" "${po_file}"
        DEPENDS "${po_file}"
        COMMENT "Compiling the ${language} translation"
        VERBATIM
    )
    install(FILES "${mo_file}" DESTINATION "${KDE_INSTALL_LOCALEDIR}/${language}/LC_MESSAGES")
    list(APPEND KENSA_MO_FILES "${mo_file}")
endforeach()
add_custom_target(kensa-translations ALL DEPENDS ${KENSA_MO_FILES})

install(TARGETS kensa ${KDE_INSTALL_TARGETS_DEFAULT_ARGS})
install(FILES data/io.github.the_beper.Kensa.desktop DESTINATION ${KDE_INSTALL_APPDIR})
install(FILES data/io.github.the_beper.Kensa.metainfo.xml DESTINATION ${KDE_INSTALL_METAINFODIR})
install(DIRECTORY data/icons/hicolor DESTINATION ${KDE_INSTALL_ICONDIR})
# The notices of build/license-files.txt: Kensa's own and those of the crates linked into the helper
file(STRINGS ${CMAKE_CURRENT_SOURCE_DIR}/build/license-files.txt KENSA_LICENSE_FILES REGEX "^[^#]")
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/build/license-files.txt)
list(TRANSFORM KENSA_LICENSE_FILES PREPEND ${CMAKE_CURRENT_SOURCE_DIR}/)
install(FILES ${KENSA_LICENSE_FILES} DESTINATION ${KDE_INSTALL_DATAROOTDIR}/licenses/io.github.the_beper.Kensa)

include(CTest)
if(BUILD_TESTING)
    find_package(Qt6 REQUIRED COMPONENTS Test)
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    # Included by path because CMAKE_MODULE_PATH holds only ECM's directories
    include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/KensaTests.cmake)

    # The fakes of the host start: the session helper's D-Bus interface, and a helper whose behaviour a test chooses
    add_executable(fake_helper tests/fakes/fake_helper.cpp)
    target_compile_definitions(fake_helper PRIVATE KENSA_VERSION="${PROJECT_VERSION}")
    target_link_libraries(fake_helper PRIVATE kensa_protocol)
    add_library(kensa_fakes STATIC tests/fakes/FakeFlatpakDevelopment.cpp)
    target_include_directories(kensa_fakes PUBLIC tests)
    target_link_libraries(kensa_fakes PUBLIC Qt6::Core Qt6::DBus)
    target_compile_definitions(kensa_fakes INTERFACE KENSA_FAKE_HELPER="$<TARGET_FILE:fake_helper>")
    kensa_add_test(host_launcher DBUS LIBS kensa_core kensa_fakes Qt6::Test)
    add_dependencies(test_host_launcher fake_helper)
    target_compile_definitions(test_host_launcher PRIVATE KENSA_VERSION="${PROJECT_VERSION}")
    kensa_add_test(helper_client LIBS kensa_core Qt6::Test)
    # The helper that cargo built, which build/check.sh names in KENSA_HELPER
    kensa_add_test(helper_real SOURCE_DIR LIBS kensa_core Qt6::Test)
    target_compile_definitions(test_helper_real PRIVATE KENSA_VERSION="${PROJECT_VERSION}")
    # The frames from the helper in tests/fixtures/hostile/frames; helper/tests/hostile_frames.rs builds them and feeds the others to the helper
    kensa_add_test(hostile_frames SOURCE_DIR LIBS kensa_core Qt6::Test)

    # The UI tests, one executable per area on the shared harness tests/UiHarness.h
    set(ui_test_libs kensa_ui kensa_uiplugin Qt6::Test Qt6::Gui Qt6::Widgets Qt6::Quick Qt6::QuickControls2 Qt6::Qml KF6::I18n KF6::I18nQml KF6::IconThemes KF6::CoreAddons)
    kensa_add_test(ui_shell OFFSCREEN I18N LIBS ${ui_test_libs})
    kensa_add_test(ui_keyboard OFFSCREEN I18N LIBS ${ui_test_libs})
    kensa_add_test(ui_helper OFFSCREEN I18N DBUS LIBS ${ui_test_libs} kensa_fakes)
    add_dependencies(test_ui_helper fake_helper)
    # The one UI area that runs in Italian: it reads the catalogs compiled into the build tree (locale/<language>/LC_MESSAGES/kensa.mo)
    kensa_add_test(ui_translation OFFSCREEN I18N LIBS ${ui_test_libs})
    target_compile_definitions(test_ui_translation PRIVATE KENSA_LOCALE_DIR="${CMAKE_CURRENT_BINARY_DIR}/locale")
    add_dependencies(test_ui_translation kensa-translations)
    # glibc ignores the language list under the C locale: the build image carries it_IT.UTF-8 for this test
    set_tests_properties(ui_translation PROPERTIES ENVIRONMENT_MODIFICATION "LC_ALL=set:it_IT.UTF-8")

    if(KENSA_PROTOTYPES)
        kensa_add_test(ui_prototypes OFFSCREEN I18N LIBS ${ui_test_libs})
        kensa_add_test(models LIBS kensa_ui Qt6::Test)
    endif()
    # The graph is product code, and its benchmark carries the label that the Bench workflow selects
    kensa_add_test(history_graph OFFSCREEN BENCH LIBS kensa_ui kensa_uiplugin Qt6::Test Qt6::Gui Qt6::Quick Qt6::Qml)

    kensa_add_test(qml_text_sources SOURCE_DIR LIBS Qt6::Test)

    # The protocol: golden frames from protocol/golden, and the decode-plus-diff benchmark
    kensa_add_test(protocol SOURCE_DIR LIBS kensa_protocol Qt6::Test)
    kensa_add_test(protocol_bench SOURCE_DIR BENCH LIBS kensa_protocol Qt6::Test)

    add_test(NAME shell_smoke
        COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/shell_smoke.py $<TARGET_FILE:kensa>)
endif()
