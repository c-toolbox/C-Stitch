#
# Copyright: 2026 Erik Sundén
# SPDX-License-Identifier: GPL-3.0-or-later
#

set(TARGET_NAME C-Stitch)
set(CJOB_TARGET_NAME C-Job)
set(CSTITCH_VERSION_MAJOR 1)
set(CSTITCH_VERSION_MINOR 2)
set(CSTITCH_VERSION_PATCH 0)
#set(CSTITCH_VERSION_PR_NAME "Beta")
#set(CSTITCH_VERSION_PR_VERS 1)

# --- C-Stitch (Main Application) ---
qt_add_executable(${TARGET_NAME})

set(CSTITCH_SOURCE_FILES
    main.cpp
    stitchapplication.cpp
    stitchapplication.h
    stitchcontroller.cpp
    stitchcontroller.h
    stitchnode.cpp
    stitchnode.h
    stitchwuffs.cpp
    stitchwuffs.h
    settings/stitchsettings.kcfg
    settings/stitchsettings.kcfgc
    utils/imagesequenceutils.cpp
    utils/imagesequenceutils.h
    utils/longpath.h
    jobqueue/stitchqueuemodel.h
    jobqueue/stitchqueuemodel.cpp
)

target_sources(${TARGET_NAME}
    PRIVATE
    ${CSTITCH_SOURCE_FILES}
    ../data/presets/default.conf
    ../data/images/images.qrc
    ../data/images/icon.rc
)
source_group(TREE ${CMAKE_CURRENT_SOURCE_DIR} PREFIX "Cpp" FILES ${CSTITCH_SOURCE_FILES})

# The queue list model is shared with C-Job (sources in cjob/); build the same file
set(CSTITCH_SHARED_SOURCE_FILES
    cjob/src/jobqueue/jobqueuemodel.cpp
    cjob/src/jobqueue/jobqueuemodel.h
)
target_sources(${TARGET_NAME} PRIVATE ${CSTITCH_SHARED_SOURCE_FILES})
source_group("Cpp/shared" FILES ${CSTITCH_SHARED_SOURCE_FILES})

find_package(QT NAMES Qt6)
if(${QT_VERSION_MAJOR} GREATER_EQUAL 6 AND ${QT_VERSION_MINOR} GREATER_EQUAL 8)
    qt_standard_project_setup(REQUIRES 6.8)
else()
    qt_standard_project_setup(REQUIRES 6.5)
endif()
qt_policy(SET QTP0001 NEW)
if(Qt6_VERSION VERSION_GREATER_EQUAL 6.8.0)
    qt_policy(SET QTP0004 NEW)
endif()

# The queue list is shared with C-Job, like its model
set(CSTITCH_QML_FILES
    qml/Main.qml
    qml/ResolutionComboBox.qml
    qml/StitchSettingsDialog.qml
    cjob/src/qml/JobQueueView.qml
)

if(CSTITCH_FAST_QML_BUILD)
    foreach(QML_FILE ${CSTITCH_QML_FILES})
        set_source_files_properties(${QML_FILE} PROPERTIES
            QT_QML_SKIP_QMLLINT TRUE
            QT_QML_SKIP_CACHEGEN TRUE
        )
    endforeach()
endif()

qt_add_qml_module(${TARGET_NAME}
    URI org.ctoolbox.cstitch
    QML_FILES
    ${CSTITCH_QML_FILES}
)
get_target_property(_qt_core_target_type Qt6::Core TYPE)
if(_qt_core_target_type STREQUAL "STATIC_LIBRARY")
    qt_import_qml_plugins(${TARGET_NAME})
else()
    set_target_properties(${TARGET_NAME} PROPERTIES QT_QML_MODULE_NO_IMPORT_SCAN TRUE)
endif()
ecm_find_qmlmodule(org.kde.kirigami REQUIRED)
source_group(Qml FILES ${CSTITCH_QML_FILES})

kconfig_add_kcfg_files(${TARGET_NAME} GENERATE_MOC settings/stitchsettings.kcfgc)

set(TARGET_LIBRARIES
    Qt6::Core
    Qt6::Gui
    Qt6::Qml
    Qt6::Quick
    Qt6::QuickControls2

    KF6::ColorScheme
    KF6::ConfigCore
    KF6::ConfigGui
    KF6::CoreAddons
    KF6::I18n
    KF6::IconThemes
    KF6::Kirigami
)

if(WIN32)
    list(APPEND TARGET_LIBRARIES opengl32)
    # UTF-8 process code page, so non-ANSI paths survive argv and narrow file APIs
    target_sources(${TARGET_NAME} PRIVATE cstitch.manifest)
endif()

if(EXISTS "${CSTITCH_WUFFS_RELEASE_DIR}/wuffs-unsupported-snapshot.c")
    target_compile_definitions(${TARGET_NAME} PRIVATE CSTITCH_WITH_WUFFS=1)
    target_include_directories(${TARGET_NAME} PRIVATE ${CSTITCH_WUFFS_RELEASE_DIR})
else()
    target_compile_definitions(${TARGET_NAME} PRIVATE CSTITCH_WITH_WUFFS=0)
    message(WARNING "Wuffs snapshot not found at ${CSTITCH_WUFFS_RELEASE_DIR}; image decode/encode wrappers will build as stubs")
endif()

if(EXISTS "${CSTITCH_SGCT_SOURCE_DIR}/CMakeLists.txt")
    # SGCT resolves its dependencies through vcpkg (see src/sgct/vcpkg.json)
    option(SGCT_SPOUT_SUPPORT "SGCT Spout support" OFF)
    option(SGCT_NDI_SUPPORT "SGCT NDI Support" OFF)
    option(SGCT_BUILD_TESTS "Build SGCT tests" OFF)
    option(SGCT_BUILD_CALIBRATOR "Build the SGCT calibrator application" OFF)
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build shared libraries" FORCE)
    if(WIN32)
        # FindVulkan only sets a config-less IMPORTED_LOCATION, which the CMAKE_MAP_IMPORTED_CONFIG_*
        # mappings in the top-level CMakeLists.txt do not fall back to
        find_package(Vulkan REQUIRED)
        get_target_property(_vulkan_library Vulkan::Vulkan IMPORTED_LOCATION)
        set_target_properties(Vulkan::Vulkan PROPERTIES IMPORTED_LOCATION_RELEASE "${_vulkan_library}")
    endif()
    add_subdirectory(${CSTITCH_SGCT_SOURCE_DIR} sgct)
    # A static SGCT only carries the stb declarations; the executable links the implementations once
    find_package(stbimage CONFIG REQUIRED)
    find_package(PNG REQUIRED)
    list(APPEND TARGET_LIBRARIES
        sgct::sgct
        PNG::PNG
        unofficial::stbimage::stbimage-read-impl
        unofficial::stbimage::stbimage-write-impl
    )
    target_compile_definitions(${TARGET_NAME} PRIVATE CSTITCH_WITH_SGCT=1)
else()
    target_compile_definitions(${TARGET_NAME} PRIVATE CSTITCH_WITH_SGCT=0)
    message(WARNING "SGCT source not found at ${CSTITCH_SGCT_SOURCE_DIR}; node mode will validate arguments but rendering is disabled")
endif()

if(MSVC)
    target_compile_options(${TARGET_NAME} PRIVATE
        /utf-8
        /wd26439
        /wd26444
        /wd26495
        /wd26813
        /wd4702
        /experimental:external /external:anglebrackets /external:templates- /external:W0
    )
endif()

if(WIN32)
    set_target_properties(${TARGET_NAME} PROPERTIES WIN32_EXECUTABLE TRUE)
endif()

target_include_directories(${TARGET_NAME} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_link_libraries(${TARGET_NAME} PRIVATE ${TARGET_LIBRARIES})
target_compile_features(${TARGET_NAME} PRIVATE cxx_std_23)
target_compile_definitions(${TARGET_NAME} PRIVATE $<$<OR:$<CONFIG:Debug>,$<CONFIG:RelWithDebInfo>>:QT_QML_DEBUG>)
target_compile_definitions(${TARGET_NAME} PUBLIC CSTITCH_VERSION="${CSTITCH_VERSION_MAJOR}.${CSTITCH_VERSION_MINOR}.${CSTITCH_VERSION_PATCH} ${CSTITCH_VERSION_PR_NAME} ${CSTITCH_VERSION_PR_VERS}")
target_compile_definitions(${TARGET_NAME} PUBLIC CSTITCH_VERSION_MAJOR=${CSTITCH_VERSION_MAJOR})
target_compile_definitions(${TARGET_NAME} PUBLIC CSTITCH_VERSION_MINOR=${CSTITCH_VERSION_MINOR})
target_compile_definitions(${TARGET_NAME} PUBLIC CSTITCH_VERSION_PATCH=${CSTITCH_VERSION_PATCH})

install(TARGETS ${TARGET_NAME} DESTINATION ${KDE_INSTALL_TARGETS_DEFAULT_ARGS})
install(DIRECTORY ../data/presets DESTINATION ${KDE_INSTALL_DATADIR}/${TARGET_NAME}/data FILES_MATCHING PATTERN "*.conf")

if(CSTITCH_INSTALL_TO_CSLICE)
    # Runtime dependencies are expected to come from the C-Slice install (same Qt/KDE stack)
    install(TARGETS ${TARGET_NAME} RUNTIME DESTINATION "${CSTITCH_CSLICE_INSTALL_DIR}/${KDE_INSTALL_BINDIR}")
    install(DIRECTORY ../data/presets DESTINATION "${CSTITCH_CSLICE_INSTALL_DIR}/${KDE_INSTALL_DATADIR}/${TARGET_NAME}/data" FILES_MATCHING PATTERN "*.conf")
endif()

if(CSTITCH_INSTALL_DEPENDENCIES)
    get_target_property(_qmake_executable Qt6::qmake IMPORTED_LOCATION)
    get_filename_component(_qt_bin_dir "${_qmake_executable}" DIRECTORY)
    get_filename_component(_qt_dir "${_qt_bin_dir}" DIRECTORY)

    option(CSTITCH_INSTALL_PLUGINS_FROM_CRAFT "Copy complete plugins folder for Qt/KDE" ON)
    if(CSTITCH_INSTALL_PLUGINS_FROM_CRAFT)
        install(CODE [[
            message("Copying Qt/KDE plugins folder")
        ]])
        install(DIRECTORY "${_qt_dir}/plugins" DESTINATION bin FILES_MATCHING PATTERN "*.dll")
    endif()

    option(CSTITCH_INSTALL_QML_FROM_CRAFT "Copy complete qml folder for Qt/KDE" ON)
    if(CSTITCH_INSTALL_QML_FROM_CRAFT)
        install(CODE [[
            message("Copying KDE qml folder")
        ]])
        install(DIRECTORY "${_qt_dir}/qml" DESTINATION bin FILES_MATCHING PATTERN "*.dll")
        install(DIRECTORY "${_qt_dir}/qml" DESTINATION bin FILES_MATCHING PATTERN "*.qmltypes")
        install(DIRECTORY "${_qt_dir}/qml" DESTINATION bin FILES_MATCHING PATTERN "qmldir")
        install(DIRECTORY "${_qt_dir}/qml/org" DESTINATION bin/qml)
    endif()

    set_property(TARGET ${TARGET_NAME} PROPERTY VS_DEBUGGER_WORKING_DIRECTORY $<TARGET_FILE_DIR:${TARGET_NAME}>)

    if(EXISTS "${CSTITCH_SGCT_SOURCE_DIR}/ext/scalable")
        set(_scalable_dir "${CSTITCH_SGCT_SOURCE_DIR}/ext/scalable")
    endif()

    # The Visual C++ runtime of the compiler. The one in the Qt/KDE folder can be older, so it isn't copied.
    # An update of Visual Studio moves it to another folder, so the next build looks for it again
    if(NOT EXISTS "${MSVC_REDIST_DIR}")
        unset(MSVC_REDIST_DIR CACHE)
    endif()
    set(CMAKE_INSTALL_OPENMP_LIBRARIES TRUE) # Kirigami.dll and b2-1.dll need vcomp140.dll
    include(InstallRequiredSystemLibraries)
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS})

    # CMAKE_HOST_SYSTEM_VERSION is "<major>.<minor>.<build>"; Windows 11 starts at build 22000
    string(REGEX REPLACE "^[0-9]+\\.[0-9]+\\.([0-9]+).*$" "\\1" OS_BUILD_NUM "${CMAKE_HOST_SYSTEM_VERSION}")
    if(OS_BUILD_NUM VERSION_GREATER_EQUAL 22000)
        message("Windows 11 or above detected, recommended to copy all DLLS from path instead of using GET_RUNTIME_DEPENDENCIES")
        set(INSTALL_GRP FALSE)
        set(INSTALL_DFP TRUE)
    else()
        message("Windows 10 or below detected, recommended to use GET_RUNTIME_DEPENDENCIES instead of copying all DLLS from path")
        set(INSTALL_GRP TRUE)
        set(INSTALL_DFP FALSE)
    endif()

    option(CSTITCH_INSTALL_GET_RUNTIME_DEPENDENCIES "When running INSTALL, look for dependencies with GET_RUNTIME_DEPENDENCIES and copy them" ${INSTALL_GRP})
    if(CSTITCH_INSTALL_GET_RUNTIME_DEPENDENCIES)
        set(MY_DEPENDENCY_PATHS ${_qt_bin_dir} ${_scalable_dir})
        install(CODE "set(MY_DEPENDENCY_PATHS \"${MY_DEPENDENCY_PATHS}\")")
        install(CODE "set(MY_EXECUTABLES \"$<TARGET_FILE:${TARGET_NAME}>\" \"$<TARGET_FILE:C-Job>\")")
        install(CODE "set(MY_EXECUTABLE_DIR \"$<TARGET_FILE_DIR:${TARGET_NAME}>\")")
        install(CODE [[
            message("Looking for dependencies of C-Stitch, C-Job and the copied Qt/KDE plugins")
            file(GLOB_RECURSE MY_PLUGINS "${CMAKE_INSTALL_PREFIX}/bin/plugins/*.dll" "${CMAKE_INSTALL_PREFIX}/bin/qml/*.dll")
            # Otherwise CMake 4.3 and newer warn about every DLL of Windows
            if(POLICY CMP0207)
                cmake_policy(SET CMP0207 NEW)
            endif()
            # The name of the Windows folder can be in upper case
            file(GET_RUNTIME_DEPENDENCIES
                EXECUTABLES ${MY_EXECUTABLES}
                MODULES ${MY_PLUGINS}
                PRE_EXCLUDE_REGEXES api-ms msvcp vcruntime concrt vcomp kernel32
                POST_EXCLUDE_REGEXES "^[A-Za-z]:[/\\][Ww][Ii][Nn][Dd][Oo][Ww][Ss][/\\]"
                CONFLICTING_DEPENDENCIES_PREFIX CONFLICTING_DEPENDENCIES
                RESOLVED_DEPENDENCIES_VAR RESOLVED_DEPENDENCIES
                UNRESOLVED_DEPENDENCIES_VAR UNRESOLVED_DEPENDENCIES
                DIRECTORIES ${MY_DEPENDENCY_PATHS}
            )
            # DLLs that were found in several folders are not in the resolved list. The one next to the
            # built C-Stitch.exe is the version it was built with
            foreach(FILENAME ${CONFLICTING_DEPENDENCIES_FILENAMES})
                if(EXISTS "${MY_EXECUTABLE_DIR}/${FILENAME}")
                    set(DEPENDENCY "${MY_EXECUTABLE_DIR}/${FILENAME}")
                else()
                    list(GET CONFLICTING_DEPENDENCIES_${FILENAME} 0 DEPENDENCY)
                endif()
                list(APPEND RESOLVED_DEPENDENCIES "${DEPENDENCY}")
            endforeach()
            foreach(DEPENDENCY ${UNRESOLVED_DEPENDENCIES})
                message(WARNING "Could not find ${DEPENDENCY}")
            endforeach()
            message("Copying detected dependencies")
            foreach(DEPENDENCY ${RESOLVED_DEPENDENCIES})
                message("Copying ${DEPENDENCY}")
                file(INSTALL
                    DESTINATION "${CMAKE_INSTALL_PREFIX}/bin"
                    FILES "${DEPENDENCY}"
                )
            endforeach()
        ]])
    endif()

    option(CSTITCH_INSTALL_DLLS_FROM_PATHS "When running INSTALL, copy all DLLS from CSTITCH_INSTALL_DLLS_FROM_PATH_LIST to the INSTALL/bin folder" ${INSTALL_DFP})
    if(CSTITCH_INSTALL_DLLS_FROM_PATHS)
        set(CIDFPL ${_qt_bin_dir})
        if(BUILD_WITH_VCPKG_SUPPORT)
            list(APPEND CIDFPL "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}/bin")
        endif()
        if(_scalable_dir)
            list(APPEND CIDFPL ${_scalable_dir})
        endif()

        set(CSTITCH_INSTALL_DLLS_FROM_PATH_LIST ${CIDFPL} CACHE STRING "The paths where to look for DLLs")
        install(CODE "set(_all_dll_copy_paths \"${CSTITCH_INSTALL_DLLS_FROM_PATH_LIST}\")")
        list(TRANSFORM CMAKE_INSTALL_SYSTEM_RUNTIME_LIBS REPLACE "^.*/" "" OUTPUT_VARIABLE _runtime_dlls)
        list(APPEND _runtime_dlls vcamp140.dll vccorlib140.dll vcruntime140_threads.dll) # Nothing uses these
        install(CODE "set(_runtime_dlls \"${_runtime_dlls}\")")
        install(CODE [[
            message("Copying all DLLs from CSTITCH_INSTALL_DLLS_FROM_PATH_LIST to install folder")
            foreach(DLL_DIR ${_all_dll_copy_paths})
                message("Looking for DLLs in ${DLL_DIR}")
                if(EXISTS "${DLL_DIR}")
                    file(GLOB DLL_FILES "${DLL_DIR}/*.dll")
                    foreach(DLL_FILE ${DLL_FILES})
                        get_filename_component(DLL_NAME "${DLL_FILE}" NAME)
                        string(TOLOWER "${DLL_NAME}" DLL_NAME)
                        list(FIND _runtime_dlls "${DLL_NAME}" RUNTIME_INDEX)
                        if(NOT RUNTIME_INDEX EQUAL -1)
                            continue()
                        endif()
                        message("Copying ${DLL_FILE}")
                        file(INSTALL
                            DESTINATION "${CMAKE_INSTALL_PREFIX}/bin"
                            FILES "${DLL_FILE}"
                        )
                    endforeach()
                else()
                    message("Directory ${DLL_DIR} does not exist")
                endif()
            endforeach()
        ]])
    endif()
endif()

# --- C-Job (sources kept in this repo under cjob/) ---
add_subdirectory(cjob/src)
