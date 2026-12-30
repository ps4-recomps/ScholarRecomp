add_executable(ds2-recomp
    main.cpp
    boot_image.cpp
    eh_frame.cpp
    cfg.cpp
    arm64_emit.cpp
    arm64_asm.cpp
    lifter.cpp
    lifter_simd.cpp
)
set_target_properties(ds2-recomp PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_include_directories(ds2-recomp PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
target_compile_options(ds2-recomp PRIVATE -Wall -Wextra -Werror)
target_link_libraries(ds2-recomp PRIVATE Zydis::Zydis)
