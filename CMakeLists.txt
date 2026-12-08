cmake_minimum_required(VERSION 3.21)
project(RiipL VERSION 1.0 LANGUAGES CXX)

set(RIIPL_BUILD_VERSION "${PROJECT_VERSION}")
find_package(Git QUIET)
if(Git_FOUND)
    execute_process(
        COMMAND ${GIT_EXECUTABLE} describe --tags --dirty
        WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}
        OUTPUT_VARIABLE RIIPL_GIT_DESCRIBE
        OUTPUT_STRIP_TRAILING_WHITESPACE
        ERROR_QUIET
        RESULT_VARIABLE RIIPL_GIT_DESCRIBE_RESULT
    )
    if(RIIPL_GIT_DESCRIBE_RESULT EQUAL 0)
        set(RIIPL_BUILD_VERSION "${RIIPL_GIT_DESCRIBE}")
    endif()
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

find_package(Qt6 6.8 REQUIRED COMPONENTS Widgets Network Concurrent Svg DBus LinguistTools)
qt_standard_project_setup(REQUIRES 6.8)

# qt_standard_project_setup enables MOC and UIC but not RCC.
set(CMAKE_AUTORCC ON)

add_compile_options(
    "$<$<CXX_COMPILER_ID:MSVC>:/utf-8>"
    "$<$<CXX_COMPILER_ID:MSVC>:/W4>"
    "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Wall;-Wextra>"
)

# Shared helpers used by the app shell and the test suite.
add_library(riipl_utils STATIC
    src/utils/AppLog.cpp
    src/utils/AppLog.h
    src/utils/AppTranslator.cpp
    src/utils/AppTranslator.h
    src/utils/SingleInstance.cpp
    src/utils/SingleInstance.h
    src/utils/TextUtils.cpp
    src/utils/TextUtils.h
)
target_include_directories(riipl_utils PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(riipl_utils PUBLIC Qt6::Core Qt6::Network)

set(CORE_SOURCES
    src/core/config/ConfigManager.cpp
    src/core/document/DocumentCache.cpp
    src/core/document/DocumentSegmenter.cpp
    src/core/history/HistoryManager.cpp
    src/core/models/Glossary.cpp
    src/core/network/ApiClient.cpp
    src/core/translation/DocumentTranslator.cpp
    src/core/translation/PromptBuilder.cpp
    src/core/translation/TranslationActivity.cpp
    src/core/translation/TranslationEngine.cpp
    src/core/translation/TranslationPool.cpp
    src/core/translation/YoloTranslator.cpp
)
set(CORE_HEADERS
    src/core/config/ConfigManager.h
    src/core/config/Defaults.h
    src/core/config/Preset.h
    src/core/document/DocumentCache.h
    src/core/document/DocumentSegmenter.h
    src/core/history/HistoryManager.h
    src/core/json/JsonUtils.h
    src/core/models/Glossary.h
    src/core/network/ApiClient.h
    src/core/translation/DocumentTranslator.h
    src/core/translation/Language.h
    src/core/translation/PromptBuilder.h
    src/core/translation/Tone.h
    src/core/translation/TranslationActivity.h
    src/core/translation/TranslationEngine.h
    src/core/translation/TranslationPool.h
    src/core/translation/YoloTranslator.h
)
add_library(riipl_core STATIC ${CORE_SOURCES} ${CORE_HEADERS})
target_include_directories(riipl_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
# Document windows count words with the helpers the translation pane uses.
target_link_libraries(riipl_core PUBLIC Qt6::Core Qt6::Network PRIVATE riipl_utils)

set(UI_SOURCES
    src/main.cpp
    src/ui/dialogs/ApiPresetDialog.cpp
    src/ui/dialogs/ContextPresetDialog.cpp
    src/ui/dialogs/GlossaryDialog.cpp
    src/ui/dialogs/HistoryDialog.cpp
    src/ui/dialogs/LanguageDialog.cpp
    src/ui/dialogs/PromptPreviewDialog.cpp
    src/ui/dialogs/SettingsDialog.cpp
    src/ui/dialogs/ToneDialog.cpp
    src/ui/mainwindow/MainWindow.cpp
    src/ui/widgets/AppFonts.cpp
    src/ui/widgets/AppIcons.cpp
    src/ui/widgets/CandidatePopup.cpp
    src/ui/widgets/ConfigEditors.cpp
    src/ui/widgets/FlowLayout.cpp
    src/ui/widgets/MessageBoxes.cpp
    src/ui/widgets/PresetBar.cpp
    src/ui/widgets/PresetListEditor.cpp
    src/ui/widgets/SessionClipboard.cpp
    src/ui/widgets/StatusPresenter.cpp
    src/ui/widgets/ThemeColors.cpp
    src/ui/widgets/TranslationEdit.cpp
    src/ui/widgets/WindowState.cpp
    src/ui/windows/DocumentTranslationWindow.cpp
)
set(UI_HEADERS
    src/ui/dialogs/ApiPresetDialog.h
    src/ui/dialogs/ContextPresetDialog.h
    src/ui/dialogs/GlossaryDialog.h
    src/ui/dialogs/HistoryDialog.h
    src/ui/dialogs/LanguageDialog.h
    src/ui/dialogs/PromptPreviewDialog.h
    src/ui/dialogs/SettingsDialog.h
    src/ui/dialogs/ToneDialog.h
    src/ui/mainwindow/MainWindow.h
    src/ui/widgets/AppFonts.h
    src/ui/widgets/AppIcons.h
    src/ui/widgets/CandidatePopup.h
    src/ui/widgets/ConfigEditors.h
    src/ui/widgets/FlowLayout.h
    src/ui/widgets/MessageBoxes.h
    src/ui/widgets/PresetBar.h
    src/ui/widgets/PresetListEditor.h
    src/ui/widgets/SessionClipboard.h
    src/ui/widgets/StatusPresenter.h
    src/ui/widgets/ThemeColors.h
    src/ui/widgets/TranslationEdit.h
    src/ui/widgets/WindowState.h
    src/ui/windows/DocumentTranslationWindow.h
)

# English is the source language, so it needs no catalog: tr() falls back to the
# source strings. Keeping a catalog for it would only embed an unused .qm.
set(TS_FILES resources/i18n/riipl_zh.ts)

qt_add_executable(riipl
    ${UI_SOURCES}
    ${UI_HEADERS}
    resources/riipl.qrc
)
target_link_libraries(riipl PRIVATE riipl_core riipl_utils Qt6::Widgets Qt6::Concurrent Qt6::Svg
                                 Qt6::DBus)

target_compile_options(riipl PRIVATE "$<$<PLATFORM_ID:Linux>:-fPIC>")
target_link_options(riipl PRIVATE "$<$<AND:$<CONFIG:Release>,$<PLATFORM_ID:Linux>>:-s>")

if(TARGET Qt6::QSvgPlugin)
    qt_import_plugins(riipl INCLUDE Qt6::QSvgPlugin)
endif()
target_compile_definitions(riipl PRIVATE RIIPL_BUILD_VERSION="${RIIPL_BUILD_VERSION}")

# Compiles the .ts catalogs into .qm files and embeds them at :/i18n, and
# exposes the standard update_translations target for refreshing the sources.
# SOURCE_TARGETS is explicit so the test target is not scanned for strings.
qt_add_translations(riipl
    TS_FILES ${TS_FILES}
    SOURCE_TARGETS riipl_core riipl_utils riipl
    LUPDATE_OPTIONS -no-obsolete
)

option(BUILD_TESTING "Build the unit test suite" OFF)
if(BUILD_TESTING)
    find_package(Qt6 6.8 REQUIRED COMPONENTS Test)
    enable_testing()
    add_subdirectory(tests/core)
endif()
