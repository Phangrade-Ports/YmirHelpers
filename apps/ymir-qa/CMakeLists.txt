include(FetchContent)

# Library-only builds don't require the frontend's vcpkg installation.
find_package(cereal CONFIG QUIET)
find_package(nlohmann_json CONFIG QUIET)
if (NOT TARGET cereal::cereal)
    FetchContent_Declare(qa_cereal
        URL https://codeload.github.com/USCiLab/cereal/tar.gz/refs/tags/v1.3.2
        URL_HASH SHA256=16a7ad9b31ba5880dac55d62b5d6f243c3ebc8d46a3514149e56b5e7ea81f85f
        SOURCE_SUBDIR headers_only)
    FetchContent_MakeAvailable(qa_cereal)
    add_library(cereal::cereal INTERFACE IMPORTED)
    target_include_directories(cereal::cereal INTERFACE "${qa_cereal_SOURCE_DIR}/include")
endif ()
if (NOT TARGET nlohmann_json::nlohmann_json)
    FetchContent_Declare(qa_json
        URL https://codeload.github.com/nlohmann/json/tar.gz/refs/tags/v3.11.3
        URL_HASH SHA256=0d8ef5af7f9794e3263480193c491549b2ba6cc74bb018906202ada498a79406
        SOURCE_SUBDIR headers_only)
    FetchContent_MakeAvailable(qa_json)
    add_library(nlohmann_json::nlohmann_json INTERFACE IMPORTED)
    target_include_directories(nlohmann_json::nlohmann_json INTERFACE "${qa_json_SOURCE_DIR}/single_include")
endif ()
if (NOT TARGET lz4::lz4)
    FetchContent_Declare(qa_lz4
        URL https://codeload.github.com/lz4/lz4/tar.gz/refs/tags/v1.10.0
        URL_HASH SHA256=537512904744b35e232912055ccf8ec66d768639ff3abe5788d90d792ec5f48b)
    FetchContent_MakeAvailable(qa_lz4)
    add_library(qa_lz4_lib STATIC "${qa_lz4_SOURCE_DIR}/lib/lz4.c")
    target_include_directories(qa_lz4_lib PUBLIC "${qa_lz4_SOURCE_DIR}/lib")
    add_library(lz4::lz4 ALIAS qa_lz4_lib)
endif ()

add_executable(ymir-qa main.cpp bundle.hpp simulation.cpp video.cpp draws.cpp sha256.cpp
    snapshot.hpp snapshot_loader.cpp snapshot_codec.cpp)
target_link_libraries(ymir-qa PRIVATE ymir::ymir-core cereal::cereal nlohmann_json::nlohmann_json lz4::lz4)
if (WIN32)
    target_link_libraries(ymir-qa PRIVATE bcrypt cabinet)
else ()
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    target_link_libraries(ymir-qa PRIVATE OpenSSL::Crypto)
endif ()
