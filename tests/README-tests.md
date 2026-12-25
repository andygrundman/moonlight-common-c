# Running tests

    cmake -B build-timing -DCMAKE_BUILD_TYPE=Debug -DBUILD_TIMING_TESTS=ON
    cmake --build build-timing
    ctest --test-dir build-timing --output-on-failure
