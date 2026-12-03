// What a program without a profiling runtime links: the function reports
// failure. This one also leaves a trace, so that a call which still reaches
// the original body, by any route, is visible to the test.
//
//   -DHOOK_WEAK    weak definition (callers go through a stub when exported)
//   -DHOOK_HIDDEN  not exported (callers branch directly)

unsigned manual_dump_effects;
const unsigned manual_dump_has_effects = 1;

#ifdef HOOK_WEAK
__attribute__((weak))
#endif
#ifdef HOOK_HIDDEN
__attribute__((visibility("hidden")))
#endif
int __llvm_profile_write_file(void) {
  __atomic_fetch_add(&manual_dump_effects, 1, __ATOMIC_RELAXED);
  return -1;
}
