// Another image that calls the dump function by name. With -DOWN_COPY it has
// its own weak definition, as every image built without a profiling runtime
// does; the loader then picks one definition for all of them.

#ifdef OWN_COPY
__attribute__((weak)) int __llvm_profile_write_file(void) { return -2; }
#else
extern int __llvm_profile_write_file(void);
#endif

int manual_dump_from_dylib(void) { return __llvm_profile_write_file(); }
