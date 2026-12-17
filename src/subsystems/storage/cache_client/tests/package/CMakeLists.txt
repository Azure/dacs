cmake_minimum_required(VERSION 3.19)

project(DACSCacheClientPackageTest LANGUAGES CXX)

set(_dacs_package_components Proto Locator)

find_package(DACS CONFIG REQUIRED
    COMPONENTS ${_dacs_package_components})

add_executable(dacs_cache_client_shared_package_test main.cpp)
target_link_libraries(
    dacs_cache_client_shared_package_test
    PRIVATE
        DACS::CacheClientShared
        DACS::CacheProto
        DACS::Locator)
