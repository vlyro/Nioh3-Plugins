get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME})

# 入口固定在根目录，功能模块按 LooseFileLoader 的约定分到 include/ 与 src/。
# 一个功能一个文件，清单见 include/plugin.h 顶部。
set(SOURCES
    main.cpp
)

file(GLOB_RECURSE MODULE_SOURCES CONFIGURE_DEPENDS
    "src/*.cpp"
    "include/*.h"
)
list(APPEND SOURCES ${MODULE_SOURCES})

configure_plugin_project(${PROJECT_NAME})
target_sources(${PROJECT_NAME} PRIVATE ${SOURCES})

target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/common/include
    ${CMAKE_SOURCE_DIR}/common/include/common
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    ${CMAKE_CURRENT_SOURCE_DIR}/include
)

# 本插件用 try/catch(...) 统一捕获错误，包括访问违例。
# MSVC 默认 /EHsc 下 catch(...) 不捕获 SEH 异常（AV 会直接崩），
# 所以这里显式开 /EHa。作用域仅限本 target，不影响其它插件。
if(MSVC)
    string(REGEX REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    string(REGEX REPLACE "/EHsc" "" CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE}")
    string(REGEX REPLACE "/EHsc" "" CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG}")
    target_compile_options(${PROJECT_NAME} PRIVATE /EHa)
endif()

target_compile_features(${PROJECT_NAME} PUBLIC
    cxx_std_23
)
