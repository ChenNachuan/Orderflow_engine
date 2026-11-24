find_package(GTest CONFIG QUIET)

if(NOT GTest_FOUND)
    include(FetchContent)
    FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
    set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
    FetchContent_MakeAvailable(googletest)
endif()

add_executable(test_order_book
    test_order_book.cpp
)

target_link_libraries(test_order_book PRIVATE
    orderflow_engine::orderflow_engine
    GTest::gtest_main
)

if(ORDERFLOW_ENGINE_ENABLE_WARNINGS)
    if(MSVC)
        target_compile_options(test_order_book PRIVATE /W4 /permissive-)
    else()
        target_compile_options(test_order_book PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

include(GoogleTest)
gtest_discover_tests(test_order_book)
