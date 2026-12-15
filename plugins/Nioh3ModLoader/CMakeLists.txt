get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME})

file(GLOB_RECURSE CORE_SOURCES CONFIGURE_DEPENDS
    "core/src/*.cpp"
    "core/include/*.h"
)
file(GLOB_RECURSE LOADER_SOURCES CONFIGURE_DEPENDS
    "src/*.cpp"
    "include/*.h"
)

configure_plugin_project(${PROJECT_NAME})
target_sources(${PROJECT_NAME} PRIVATE
    main.cpp
    ${CORE_SOURCES}
    ${LOADER_SOURCES}
)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/common/include
    ${CMAKE_SOURCE_DIR}/common/include/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/core/src
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)

target_compile_definitions(${PROJECT_NAME} PRIVATE
    NIOH3_MOD_LOADER=1
    NIOH3_PLUGIN_NAME="${PROJECT_NAME}"
    NIOH3_CONFIG_SECTION="${PROJECT_NAME}"
    NIOH3_MODS_DIRECTORY="mods"
    NIOH3_TEXTURE_DIRECTORY="${PROJECT_NAME}_textures"
)

if(MSVC)
    string(REGEX REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    string(REGEX REPLACE "/EHsc" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
    string(REGEX REPLACE "/EHsc" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    target_compile_options(${PROJECT_NAME} PRIVATE /EHa)
    # The plugin is post-mortemed from Nioh3ModLoader_diagnostics.log, which records module-relative
    # addresses and nothing else, so a symbol map is the only way to name a faulting frame.
    target_link_options(${PROJECT_NAME} PRIVATE /MAP)
endif()

target_compile_features(${PROJECT_NAME} PUBLIC cxx_std_23)

add_executable(${PROJECT_NAME}ArchiveCheck EXCLUDE_FROM_ALL
    tests/texture_archive_check.cpp src/texture_archive.cpp src/dds_export.cpp)
target_include_directories(${PROJECT_NAME}ArchiveCheck PRIVATE include)
target_compile_features(${PROJECT_NAME}ArchiveCheck PRIVATE cxx_std_23)
target_link_libraries(${PROJECT_NAME}ArchiveCheck PRIVATE ZLIB::ZLIB)

add_executable(${PROJECT_NAME}ConfigTests
    tests/tests_main.cpp
    tests/draw_selection_tests.cpp
    tests/dds_export_coverage_tests.cpp
    src/draw_selection.cpp
    src/dds_export.cpp
    core/src/config.cpp
)
target_include_directories(${PROJECT_NAME}ConfigTests PRIVATE
    ${CMAKE_SOURCE_DIR}/common/include
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_CURRENT_SOURCE_DIR}/core/include
)
target_compile_features(${PROJECT_NAME}ConfigTests PRIVATE cxx_std_23)
target_link_libraries(${PROJECT_NAME}ConfigTests PRIVATE
    common_lib
)
if(MSVC)
    target_compile_options(${PROJECT_NAME}ConfigTests PRIVATE /EHsc)
    target_compile_options(${PROJECT_NAME}ArchiveCheck PRIVATE /EHsc)
endif()
