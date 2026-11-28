add_executable(orderflow_replay_bench
    event_source.cpp
    replay_benchmark.cpp
)

target_link_libraries(orderflow_replay_bench PRIVATE
    orderflow_engine::orderflow_engine
)

if(ORDERFLOW_ENGINE_ENABLE_WARNINGS)
    if(MSVC)
        target_compile_options(orderflow_replay_bench PRIVATE /W4 /permissive-)
    else()
        target_compile_options(orderflow_replay_bench PRIVATE -Wall -Wextra -Wpedantic)
    endif()
endif()
