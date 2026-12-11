find_package(RapidJSON CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(directxtk CONFIG REQUIRED)

add_executable(DCMFSkinPack WIN32 main.cpp Preview.cpp)
target_link_libraries(DCMFSkinPack PRIVATE comctl32.lib uxtheme.lib ZLIB::ZLIB lz4::lz4 d3d11.lib d3dcompiler.lib Microsoft::DirectXTK)
target_include_directories(DCMFSkinPack SYSTEM PRIVATE ${RAPIDJSON_INCLUDE_DIRS})
target_compile_definitions(DCMFSkinPack PRIVATE DCMF_VERSION="${PROJECT_VERSION}" UNICODE _UNICODE NOMINMAX)
