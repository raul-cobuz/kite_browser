cmake_minimum_required(VERSION 3.16)
project(kite_browser VERSION 0.1.0 LANGUAGES CXX ASM)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(DEFINED ENV{SOURCE_DATE_EPOCH} AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    add_compile_options("-ffile-prefix-map=${CMAKE_CURRENT_SOURCE_DIR}=.")
endif()

find_package(PkgConfig REQUIRED)
find_path(SECRET_INCLUDE_DIR libsecret/secret.h PATH_SUFFIXES libsecret-1 REQUIRED)
find_library(SECRET_LIBRARY NAMES secret-1 libsecret-1.so.0 REQUIRED)
add_library(kite_secret INTERFACE)
target_include_directories(kite_secret INTERFACE "${SECRET_INCLUDE_DIR}")
target_link_libraries(kite_secret INTERFACE "${SECRET_LIBRARY}")

pkg_check_modules(GLIB REQUIRED IMPORTED_TARGET glib-2.0)
pkg_check_modules(GIO REQUIRED IMPORTED_TARGET gio-2.0)
pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
pkg_check_modules(WEBKIT2 REQUIRED IMPORTED_TARGET webkit2gtk-4.1)
pkg_check_modules(JSC REQUIRED IMPORTED_TARGET javascriptcoregtk-4.1)
pkg_check_modules(LIBXML2 REQUIRED IMPORTED_TARGET libxml-2.0)
pkg_check_modules(SQLITE3 REQUIRED IMPORTED_TARGET sqlite3>=3.34)

find_path(SODIUM_INCLUDE_DIR sodium.h REQUIRED)
find_library(SODIUM_LIBRARY NAMES sodium libsodium.so.23 REQUIRED)
find_path(ARCHIVE_INCLUDE_DIR archive.h REQUIRED)
find_library(ARCHIVE_LIBRARY NAMES archive libarchive.so.13 REQUIRED)
find_path(CRYPTO_INCLUDE_DIR openssl/evp.h PATH_SUFFIXES node REQUIRED)
find_library(CRYPTO_LIBRARY NAMES crypto libcrypto.so.3 REQUIRED)

find_package(Python3 REQUIRED COMPONENTS Interpreter)
set(generated_dir "${CMAKE_CURRENT_BINARY_DIR}/generated")
configure_file(data/avatar_colors.json.in data/avatar_colors.json COPYONLY)
add_custom_command(
    OUTPUT "${generated_dir}/tracking_params.inc" "${generated_dir}/avatar_colors_gen.h"
           "${generated_dir}/avatar_colors_gen.css"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/scripts/generate_browser_data.py"
            "${CMAKE_CURRENT_SOURCE_DIR}/data/tracking_params.json"
            "${CMAKE_CURRENT_BINARY_DIR}/data/avatar_colors.json" "${generated_dir}"
    DEPENDS scripts/generate_browser_data.py data/tracking_params.json "${CMAKE_CURRENT_BINARY_DIR}/data/avatar_colors.json"
    VERBATIM
)

# Testable, UI-independent logic.
add_library(kite_core STATIC
    "${generated_dir}/tracking_params.inc"
    "${generated_dir}/avatar_colors_gen.h"
    src/adblock_rules.cpp
    src/ai_logic.cpp
    src/bookmark_html.cpp
    src/bridge_logic.cpp
    src/browser_importer.cpp
    src/extension_dnr.cpp
    src/extension_zip.cpp
    src/history.cpp
    src/i18n.cpp
    src/suggestions.cpp
    src/omnibox.cpp
    src/password_manager.cpp
    src/profile.cpp
    src/backup.cpp
    src/backup_schedule.cpp
    src/reader_rules.cpp
    src/secrets.cpp
    src/sync_crypto.cpp
    src/session.cpp
    src/settings.cpp
    src/sync.cpp
    src/tab_sleep_logic.cpp
    src/theme_logic.cpp
    src/updater_logic.cpp
    src/url_utils.cpp
)
target_compile_definitions(kite_core PUBLIC KITE_VERSION="${PROJECT_VERSION}")
target_include_directories(kite_core PUBLIC src "${generated_dir}" "${SODIUM_INCLUDE_DIR}"
                                     PRIVATE "${ARCHIVE_INCLUDE_DIR}" "${CRYPTO_INCLUDE_DIR}")
target_link_libraries(kite_core PUBLIC PkgConfig::GLIB PkgConfig::SQLITE3 PkgConfig::JSC
                                   PRIVATE PkgConfig::GIO PkgConfig::LIBXML2 kite_secret "${SODIUM_LIBRARY}" "${ARCHIVE_LIBRARY}" "${CRYPTO_LIBRARY}")
target_compile_options(kite_core PRIVATE -Wall -Wextra)

find_program(MSGFMT_EXECUTABLE msgfmt)
set(KITE_MO_FILES)
if(MSGFMT_EXECUTABLE)
    file(GLOB KITE_PO_FILES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/po/*.po")
    foreach(po_file ${KITE_PO_FILES})
        get_filename_component(lang "${po_file}" NAME_WE)
        set(mo_dir "${CMAKE_CURRENT_BINARY_DIR}/locale/${lang}/LC_MESSAGES")
        set(mo_file "${mo_dir}/kite.mo")
        add_custom_command(
            OUTPUT "${mo_file}"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${mo_dir}"
            COMMAND "${MSGFMT_EXECUTABLE}" -o "${mo_file}" "${po_file}"
            DEPENDS "${po_file}"
            COMMENT "Compiling locale ${lang}"
            VERBATIM
        )
        list(APPEND KITE_MO_FILES "${mo_file}")
    endforeach()
    add_custom_target(kite_locales ALL DEPENDS ${KITE_MO_FILES})
endif()

configure_file(src/flash_assets.S.in flash_assets.S @ONLY)
set_source_files_properties("${CMAKE_CURRENT_BINARY_DIR}/flash_assets.S" PROPERTIES
    OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/ruffle/LICENSE_MIT;${CMAKE_CURRENT_SOURCE_DIR}/third_party/ruffle/ruffle.js;${CMAKE_CURRENT_SOURCE_DIR}/third_party/ruffle/ruffle_web_bg.RZPQPLWJ.wasm;${CMAKE_CURRENT_SOURCE_DIR}/third_party/ruffle/ruffle_web-wasm_mvp_bg.SSC7XAB6.wasm")

set(KITE_UI_SOURCES
    "${CMAKE_CURRENT_BINARY_DIR}/flash_assets.S"
    src/flash.cpp
    src/adblock.cpp
    src/ai_chat.cpp
    src/app_context.cpp
    src/backup_scheduler.cpp
    src/browser_window.cpp
    src/collections.cpp
    src/command_palette.cpp
    src/dark_mode.cpp
    src/downloads.cpp
    src/errors.cpp
    src/extensions.cpp
    src/find_bar.cpp
    src/kite_pages.cpp
    src/page_tools.cpp
    src/passwords.cpp
    src/permissions.cpp
    src/privacy.cpp
    src/privacy_tools.cpp
    src/tabs.cpp
    src/tracking_protection.cpp
    src/youtube_adblock.cpp
)

function(kite_add_browser target)
    add_executable(${target} src/main.cpp ${KITE_UI_SOURCES})
    target_link_libraries(${target} PRIVATE kite_core kite_secret PkgConfig::GTK3 PkgConfig::WEBKIT2 PkgConfig::JSC)
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wno-unused-parameter)
    if(TARGET kite_locales)
        add_dependencies(${target} kite_locales)
    endif()
    set_target_properties(${target} PROPERTIES
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_DEBUG "${CMAKE_CURRENT_SOURCE_DIR}"
        RUNTIME_OUTPUT_DIRECTORY_RELEASE "${CMAKE_CURRENT_SOURCE_DIR}"
    )
endfunction()

kite_add_browser(mybrowser)
kite_add_browser(mybrowser-debug)
set_target_properties(mybrowser-debug PROPERTIES EXCLUDE_FROM_ALL TRUE)
target_compile_options(mybrowser-debug PRIVATE -g -O0 -UNDEBUG)

include(GNUInstallDirs)
install(TARGETS mybrowser RUNTIME DESTINATION "${CMAKE_INSTALL_BINDIR}")
install(FILES filters.json DESTINATION "${CMAKE_INSTALL_DATADIR}/kite")
install(FILES data/kite.svg DESTINATION "${CMAKE_INSTALL_DATADIR}/icons/hicolor/scalable/apps")
install(FILES packaging/flatpak/io.github.kitebrowser.Kite.metainfo.xml DESTINATION "${CMAKE_INSTALL_DATADIR}/metainfo")
if(TARGET kite_locales)
    install(DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/locale/" DESTINATION "${CMAKE_INSTALL_DATADIR}/locale")
endif()

include(CTest)
if(BUILD_TESTING)
    add_executable(test_extensions tests/test_extensions.cpp ${KITE_UI_SOURCES})
    target_link_libraries(test_extensions PRIVATE kite_core kite_secret PkgConfig::GTK3 PkgConfig::WEBKIT2)
    target_compile_options(test_extensions PRIVATE -Wall -Wextra -Wno-unused-parameter)
    add_test(NAME extensions COMMAND test_extensions)
    set_tests_properties(extensions PROPERTIES SKIP_RETURN_CODE 77)

    add_executable(test_tracking_params tests/test_tracking_params.cpp)
    target_link_libraries(test_tracking_params PRIVATE kite_core)
    target_compile_options(test_tracking_params PRIVATE -Wall -Wextra)
    add_test(NAME tracking_params COMMAND test_tracking_params)

    add_executable(test_url_utils tests/test_url_utils.cpp)
    target_link_libraries(test_url_utils PRIVATE kite_core)
    target_compile_options(test_url_utils PRIVATE -Wall -Wextra)
    add_test(NAME url_utils COMMAND test_url_utils)

    add_executable(test_settings tests/test_settings.cpp)
    target_link_libraries(test_settings PRIVATE kite_core)
    target_compile_options(test_settings PRIVATE -Wall -Wextra)
    add_test(NAME settings COMMAND test_settings)

    add_executable(test_secrets tests/test_secrets.cpp)
    target_link_libraries(test_secrets PRIVATE kite_core)
    target_compile_options(test_secrets PRIVATE -Wall -Wextra)
    add_test(NAME secrets COMMAND test_secrets)

    add_executable(test_history tests/test_history.cpp)
    target_link_libraries(test_history PRIVATE kite_core)
    target_compile_options(test_history PRIVATE -Wall -Wextra)
    add_test(NAME history COMMAND test_history)

    add_executable(test_session tests/test_session.cpp)
    target_link_libraries(test_session PRIVATE kite_core)
    target_compile_options(test_session PRIVATE -Wall -Wextra)
    add_test(NAME session COMMAND test_session)

    add_executable(test_adblock_rules tests/test_adblock_rules.cpp)
    target_link_libraries(test_adblock_rules PRIVATE kite_core)
    target_compile_options(test_adblock_rules PRIVATE -Wall -Wextra)
    add_test(NAME adblock_rules COMMAND test_adblock_rules)

    add_executable(test_profile tests/test_profile.cpp)
    target_link_libraries(test_profile PRIVATE kite_core)
    target_compile_options(test_profile PRIVATE -Wall -Wextra)
    add_test(NAME profile COMMAND test_profile)

    add_executable(test_omnibox tests/test_omnibox.cpp)
    target_link_libraries(test_omnibox PRIVATE kite_core)
    target_compile_options(test_omnibox PRIVATE -Wall -Wextra)
    add_test(NAME omnibox COMMAND test_omnibox)

    add_executable(test_sync tests/test_sync.cpp)
    target_link_libraries(test_sync PRIVATE kite_core)
    target_compile_options(test_sync PRIVATE -Wall -Wextra)
    add_test(NAME sync COMMAND test_sync)

    add_executable(test_bridge_logic tests/test_bridge_logic.cpp)
    target_link_libraries(test_bridge_logic PRIVATE kite_core)
    target_compile_options(test_bridge_logic PRIVATE -Wall -Wextra)
    add_test(NAME bridge_logic COMMAND test_bridge_logic)

    add_executable(test_extension_dnr tests/test_extension_dnr.cpp)
    target_link_libraries(test_extension_dnr PRIVATE kite_core)
    target_compile_options(test_extension_dnr PRIVATE -Wall -Wextra)
    add_test(NAME extension_dnr COMMAND test_extension_dnr)

    add_executable(test_crx3 tests/test_crx3.cpp)
    target_include_directories(test_crx3 PRIVATE "${CRYPTO_INCLUDE_DIR}")
    target_link_libraries(test_crx3 PRIVATE kite_core "${CRYPTO_LIBRARY}")
    target_compile_options(test_crx3 PRIVATE -Wall -Wextra)
    add_test(NAME crx3 COMMAND test_crx3)

    add_executable(test_ai_logic tests/test_ai_logic.cpp)
    target_link_libraries(test_ai_logic PRIVATE kite_core)
    target_compile_options(test_ai_logic PRIVATE -Wall -Wextra)
    add_test(NAME ai_logic COMMAND test_ai_logic)

    add_executable(test_tab_sleep tests/test_tab_sleep.cpp)
    target_link_libraries(test_tab_sleep PRIVATE kite_core)
    target_compile_options(test_tab_sleep PRIVATE -Wall -Wextra)
    add_test(NAME tab_sleep COMMAND test_tab_sleep)

    add_executable(test_theme_logic tests/test_theme_logic.cpp)
    target_link_libraries(test_theme_logic PRIVATE kite_core)
    target_compile_options(test_theme_logic PRIVATE -Wall -Wextra)
    add_test(NAME theme_logic COMMAND test_theme_logic)

    add_executable(test_i18n tests/test_i18n.cpp)
    target_link_libraries(test_i18n PRIVATE kite_core)
    target_compile_options(test_i18n PRIVATE -Wall -Wextra)
    if(TARGET kite_locales)
        add_dependencies(test_i18n kite_locales)
    endif()
    add_test(NAME i18n COMMAND test_i18n)

    add_executable(test_updater tests/test_updater.cpp)
    target_link_libraries(test_updater PRIVATE kite_core)
    target_compile_options(test_updater PRIVATE -Wall -Wextra)
    add_test(NAME updater COMMAND test_updater)

    add_executable(test_p1_features tests/test_p1_features.cpp)
    target_link_libraries(test_p1_features PRIVATE kite_core)
    target_compile_options(test_p1_features PRIVATE -Wall -Wextra)
    add_test(NAME p1_features COMMAND test_p1_features)

    add_executable(test_privacy_passwords tests/test_privacy_passwords.cpp)
    target_link_libraries(test_privacy_passwords PRIVATE kite_core)
    target_compile_options(test_privacy_passwords PRIVATE -Wall -Wextra)
    add_test(NAME privacy_passwords COMMAND test_privacy_passwords)

    add_executable(test_backup_schedule tests/test_backup_schedule.cpp)
    target_link_libraries(test_backup_schedule PRIVATE kite_core)
    target_compile_options(test_backup_schedule PRIVATE -Wall -Wextra)
    add_test(NAME backup_schedule COMMAND test_backup_schedule)

    add_test(NAME adblock_filters COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_filters.py)
    set_tests_properties(adblock_filters PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()
