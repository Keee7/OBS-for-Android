cmake_minimum_required(VERSION 3.24)
project(android-sample-tint-filter VERSION 1.0.0 LANGUAGES C)

find_package(OBSAndroidPlugin REQUIRED)

add_library(android-sample-tint-filter MODULE src/tint-filter.c)
target_link_libraries(android-sample-tint-filter PRIVATE OBS::libobs OBS::frontend-api)
obs_android_configure_plugin(android-sample-tint-filter)
