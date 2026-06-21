cmake_minimum_required(VERSION 3.19)

include(${C74_MAX_SDK_BASE_DIR}/script/max-pretarget.cmake)

add_library(bbox MODULE bbox.c xeno_follower.c bbox_context.c)

target_include_directories(bbox PRIVATE
    ${C74_INCLUDES}
)

include(${C74_MAX_SDK_BASE_DIR}/script/max-posttarget.cmake)
