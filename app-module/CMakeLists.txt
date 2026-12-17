cmake_minimum_required(VERSION 3.14)
project(FeedbackCorePlugin LANGUAGES CXX)

if(DEFINED ENV{LOGOS_MODULE_BUILDER_ROOT})
    include($ENV{LOGOS_MODULE_BUILDER_ROOT}/cmake/LogosModule.cmake)
else()
    message(FATAL_ERROR "LogosModule.cmake not found. Set LOGOS_MODULE_BUILDER_ROOT (nix provides it).")
endif()

find_package(PkgConfig REQUIRED)
pkg_check_modules(sodium REQUIRED IMPORTED_TARGET libsodium)  # crypto_box_seal to the Desk key

# Universal module: src/feedback_core_impl.h is the API; the builder derives the LIDL contract and
# the plugin glue from it. Unit tests (tests/run.sh) build the logic alone against Qt Core.
logos_module(
    NAME feedback_core
    SOURCES
        src/feedback_core_impl.h
        src/feedback_core_impl.cpp
        src/FeedbackEngine.h
        src/FeedbackEngine.cpp
        src/FeedbackLogic.h
        src/FeedbackLogic.cpp
        src/FeedbackPow.h
        src/FeedbackPow.cpp
    INCLUDE_DIRS
        src
    LINK_LIBRARIES
        PkgConfig::sodium
)
