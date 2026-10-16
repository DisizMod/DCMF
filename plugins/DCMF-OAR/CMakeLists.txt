# OAR conditions that ask DCMF whether a modifier is active or a clip is playing
set(VCPKG_APPLOCAL_DEPS OFF)

add_commonlibsse_plugin(DCMF-OAR
    SOURCES
    src/main.cpp
    src/Conditions.cpp
    include/OAR/OpenAnimationReplacer-ConditionTypes.cpp
    include/OAR/OpenAnimationReplacerAPI-Conditions.cpp
    NAME "DCMF OAR Conditions"
    AUTHOR "DisizMod"
    VERSION 1.0.0
    USE_ADDRESS_LIBRARY
)

target_include_directories(DCMF-OAR PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/include/OAR"
    "${PROJECT_SOURCE_DIR}/src/API")

target_precompile_headers(DCMF-OAR PRIVATE src/PCH.h)

# OAR's API files are its own and not held to this project's warning level
if(MSVC)
    target_compile_options(DCMF-OAR PRIVATE /W0)
endif()

target_compile_options(DCMF-OAR PRIVATE "$<$<CONFIG:Release>:/Zi>")
target_link_options(DCMF-OAR PRIVATE "$<$<CONFIG:Release>:/DEBUG;/OPT:REF;/OPT:ICF>")

set(DCMF_OAR_DEPLOY_DIR
    "$ENV{LOCALAPPDATA}/ModOrganizer/Skyrim Special Edition/mods/DCMF OAR Conditions"
    CACHE PATH "Mod folder the built DCMF-OAR.dll is copied into")

if(DCMF_OAR_DEPLOY_DIR)
    add_custom_command(TARGET DCMF-OAR POST_BUILD
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${DCMF_OAR_DEPLOY_DIR}/SKSE/Plugins"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_FILE:DCMF-OAR>" "${DCMF_OAR_DEPLOY_DIR}/SKSE/Plugins/"
        COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                "$<TARGET_PDB_FILE:DCMF-OAR>" "${DCMF_OAR_DEPLOY_DIR}/SKSE/Plugins/"
        COMMENT "Deploying DCMF-OAR.dll to ${DCMF_OAR_DEPLOY_DIR}")
endif()
