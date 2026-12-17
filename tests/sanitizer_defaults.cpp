#if defined(ORGNESS_SANITIZERS_ENABLED)
extern "C" {

// Default sanitizer runtime options for orgness_tests so both
// catch_discover_tests() and ctest work cleanly even when desktop environments
// (e.g. NoMachine) inject unrelated libraries via LD_PRELOAD.
const char* __asan_default_options() {
  return "verify_asan_link_order=0:detect_leaks=1:"
         "detect_stack_use_after_return=1:"
         "check_initialization_order=1:strict_init_order=1:symbolize=1";
}

const char* __ubsan_default_options() {
  return "print_stacktrace=1:halt_on_error=1";
}

const char* __lsan_default_options() {
  return "fast_unwind_on_malloc=0";
}

}  // extern "C"
#endif
