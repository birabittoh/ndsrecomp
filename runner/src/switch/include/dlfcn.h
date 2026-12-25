// The Switch has no dynamic loader: every lookup fails, so code with a
// fallback (volk, handed the linked-in driver) takes it.
#pragma once
#define RTLD_LAZY 1
#define RTLD_NOW 2
#define RTLD_LOCAL 0
static inline void* dlopen(const char* path, int mode) {
    (void)path; (void)mode;
    return 0;
}
static inline void* dlsym(void* handle, const char* name) {
    (void)handle; (void)name;
    return 0;
}
static inline int dlclose(void* handle) { (void)handle; return 0; }
static inline const char* dlerror(void) { return "no dynamic loader"; }
