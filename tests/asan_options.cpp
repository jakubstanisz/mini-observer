// Homebrew's GoogleTest is built without ASan. It shares std::vector<std::string> code with
// our instrumented objects, which gives false container-overflow reports inside gtest itself:
// https://github.com/google/sanitizers/wiki/AddressSanitizerContainerOverflow
// All other ASan checks stay on.
#if defined(__APPLE__) && defined(__has_feature)
#if __has_feature(address_sanitizer)
extern "C" const char* __asan_default_options();
extern "C" const char* __asan_default_options() { return "detect_container_overflow=0"; }
#endif
#endif
