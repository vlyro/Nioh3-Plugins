get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME})

configure_plugin_project(${PROJECT_NAME})

target_sources(${PROJECT_NAME} PRIVATE
    main.cpp
    src/hooks.cpp
    src/boss_draw.cpp
    src/records.cpp
    src/resolver.cpp
    src/loot_clear.cpp
)

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/include
    ${CMAKE_SOURCE_DIR}/common/include
    ${CMAKE_SOURCE_DIR}/common/include/common
)

target_compile_features(${PROJECT_NAME} PUBLIC cxx_std_23)
