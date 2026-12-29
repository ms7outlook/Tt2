# Sanitizer flags, applied globally when enabled so that third-party code is
# instrumented too - a driver plugin's protocol stack is exactly where we want
# ASan to look.

set(_otgate_san_flags "")

if(OTGATE_ENABLE_ASAN)
    if(OTGATE_ENABLE_TSAN)
        message(FATAL_ERROR "otgate: ASan and TSan cannot be enabled together")
    endif()
    list(APPEND _otgate_san_flags -fsanitize=address -fno-omit-frame-pointer)
endif()

if(OTGATE_ENABLE_UBSAN)
    list(APPEND _otgate_san_flags
        -fsanitize=undefined
        -fno-sanitize-recover=undefined
        -fno-omit-frame-pointer)
endif()

if(OTGATE_ENABLE_TSAN)
    list(APPEND _otgate_san_flags -fsanitize=thread -fno-omit-frame-pointer)
endif()

if(_otgate_san_flags)
    if(MSVC)
        message(WARNING "otgate: sanitizer flags are gcc/clang only; ignoring")
    else()
        add_compile_options(${_otgate_san_flags})
        add_link_options(${_otgate_san_flags})
        message(STATUS "otgate: sanitizers -> ${_otgate_san_flags}")
    endif()
endif()

if(OTGATE_ENABLE_COVERAGE)
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
        add_compile_options(-fprofile-instr-generate -fcoverage-mapping)
        add_link_options(-fprofile-instr-generate)
    else()
        add_compile_options(--coverage -fprofile-abs-path)
        add_link_options(--coverage)
    endif()
endif()
