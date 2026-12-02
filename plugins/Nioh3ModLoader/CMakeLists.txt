get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME})

set(PROBE_DIR ${CMAKE_SOURCE_DIR}/plugins/MeshTokenProbe)
file(GLOB PROBE_SOURCES CONFIGURE_DEPENDS
    "${PROBE_DIR}/src/*.cpp"
    "${PROBE_DIR}/include/*.h"
)
file(GLOB_RECURSE LOADER_SOURCES CONFIGURE_DEPENDS
    "src/*.cpp"
    "include/*.h"
)

configure_plugin_project(${PROJECT_NAME})
target_sources(${PROJECT_NAME} PRIVATE
    main.cpp
    ${PROBE_SOURCES}
    ${LOADER_SOURCES}
)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/common/include
    ${CMAKE_SOURCE_DIR}/common/include/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${PROBE_DIR}/src
    ${PROBE_DIR}/include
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
endif()

target_compile_features(${PROJECT_NAME} PUBLIC cxx_std_23)

add_executable(${PROJECT_NAME}ConfigTests
    tests/migoto_parser_tests.cpp
    tests/draw_selection_tests.cpp
    src/migoto_parser.cpp
    src/dds_export.cpp
    src/draw_selection.cpp
    src/model_identity.cpp
    src/model_texture_map.cpp
    ${PROBE_DIR}/src/g1t_texture.cpp
)
target_include_directories(${PROJECT_NAME}ConfigTests PRIVATE
    ${CMAKE_SOURCE_DIR}/common/include
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${PROBE_DIR}/include
)
target_compile_features(${PROJECT_NAME}ConfigTests PRIVATE cxx_std_23)
target_link_libraries(${PROJECT_NAME}ConfigTests PRIVATE
    common_lib
    nlohmann_json::nlohmann_json
    ZLIB::ZLIB
)
if(MSVC)
    target_compile_options(${PROJECT_NAME}ConfigTests PRIVATE /EHsc)
endif()
