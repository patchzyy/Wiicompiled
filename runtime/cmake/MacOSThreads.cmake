block(PROPAGATE has_jthread)
    set(thread_probe [=[
        #include <thread>
        #include <stop_token>
        int main() {
            std::jthread worker([](std::stop_token token) {
                std::stop_callback wake(token, [] {});
            });
            worker.request_stop();
        }
    ]=])
    try_compile(has_jthread SOURCE_FROM_CONTENT probe.cpp "${thread_probe}"
        CXX_STANDARD 20 NO_CACHE OUTPUT_VARIABLE standard_output)
    if(NOT has_jthread)
        # older apple libc++ versions gate jthread behind this define
        try_compile(has_experimental_jthread SOURCE_FROM_CONTENT probe.cpp "${thread_probe}"
            CXX_STANDARD 20 COMPILE_DEFINITIONS -D_LIBCPP_ENABLE_EXPERIMENTAL
            NO_CACHE OUTPUT_VARIABLE experimental_output)
        if(NOT has_experimental_jthread)
            # keep the compiler diagnostic without logging the full build command
            foreach(mode IN ITEMS standard experimental)
                string(REGEX MATCH "(fatal error: |error: |ld: |Undefined symbols for )[^\r\n]+"
                    ${mode}_error "${${mode}_output}")
                if(NOT ${mode}_error)
                    set(${mode}_error "see the CMake configure log for details")
                endif()
            endforeach()
            message(FATAL_ERROR
                "The macOS toolchain failed Aurora's C++20 std::jthread and std::stop_token check.\n"
                "Standard libc++: ${standard_error}\n"
                "Experimental libc++: ${experimental_error}\n"
                "Check the selected Xcode or Command Line Tools installation with xcode-select -p.")
        endif()
    endif()
endblock()
