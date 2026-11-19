# 获取当前文件夹名称作为项目名称
get_filename_component(PROJECT_NAME ${CMAKE_CURRENT_SOURCE_DIR} NAME)
project(${PROJECT_NAME})

# 收集源文件（一个功能一个文件，见 plugin.h 顶部的清单）
# CONFIGURE_DEPENDS: 新增/删除源文件后自动重新配置，不用手动 rerun cmake
file(GLOB_RECURSE SOURCES CONFIGURE_DEPENDS
    "*.cpp"
    "*.h"
)

# 配置插件项目
configure_plugin_project(${PROJECT_NAME})

# 添加源文件
target_sources(${PROJECT_NAME} PRIVATE ${SOURCES})

# 添加common库的头文件路径
target_include_directories(${PROJECT_NAME} PRIVATE
    ${CMAKE_SOURCE_DIR}/common/include
    ${CMAKE_SOURCE_DIR}/common/include/common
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
