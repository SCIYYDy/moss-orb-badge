set(ORB_SVC_SRCS
    "svc_base64.c"
    "svc_live.c"
    "svc_asr_rt.c"
    "svc_asr_file.c"
    "svc_llm.c"
    "svc_imagegen.c"
)

if(ESP_PLATFORM)
    idf_component_register(
        SRCS ${ORB_SVC_SRCS}
        INCLUDE_DIRS "."
        REQUIRES ui json
        PRIV_REQUIRES orb_net
    )
    set_property(TARGET ${COMPONENT_LIB} PROPERTY LINK_INTERFACE_MULTIPLICITY 4)
    if(NOT CMAKE_BUILD_EARLY_EXPANSION AND
       DEFINED ENV{ORB_MOSS_LIVE_API_KEY_OVERRIDE} AND
       NOT "$ENV{ORB_MOSS_LIVE_API_KEY_OVERRIDE}" STREQUAL "")
        set_source_files_properties(svc_live.c PROPERTIES
            COMPILE_DEFINITIONS "ORB_MOSS_LIVE_API_KEY_OVERRIDE=\"$ENV{ORB_MOSS_LIVE_API_KEY_OVERRIDE}\""
        )
        message(STATUS "svc: MOSS Live local compile-time key override active (source=override, redacted)")
    endif()
else()
    add_library(orb_svc STATIC ${ORB_SVC_SRCS})
    target_include_directories(orb_svc PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/../ui"
    )
    if(CJSON_INCLUDE_DIRS)
        target_include_directories(orb_svc PUBLIC ${CJSON_INCLUDE_DIRS})
    endif()
    if(CJSON_LIBRARIES)
        target_link_libraries(orb_svc PUBLIC ${CJSON_LIBRARIES})
    endif()
    if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
        target_compile_options(orb_svc PRIVATE -Wall -Wextra -Wno-unused-parameter)
    endif()
    if(DEFINED ENV{ORB_MOSS_LIVE_API_KEY_OVERRIDE} AND
       NOT "$ENV{ORB_MOSS_LIVE_API_KEY_OVERRIDE}" STREQUAL "")
        set_source_files_properties(svc_live.c PROPERTIES
            COMPILE_DEFINITIONS "ORB_MOSS_LIVE_API_KEY_OVERRIDE=\"$ENV{ORB_MOSS_LIVE_API_KEY_OVERRIDE}\""
        )
        message(STATUS "orb_svc: MOSS Live local compile-time key override active (source=override, redacted)")
    endif()
endif()
