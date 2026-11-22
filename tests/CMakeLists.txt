add_executable(test_order_book
    test_order_book.cpp
)

target_link_libraries(test_order_book PRIVATE
    orderflow_engine::orderflow_engine
)

if(ORDERFLOW_ENGINE_ENABLE_WARNINGS)
    if(MSVC)
        target_compile_options(test_order_book PRIVATE /W4 /permissive-)
    else()
        target_compile_options(test_order_book PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()

add_test(NAME order_book_tests COMMAND test_order_book)
