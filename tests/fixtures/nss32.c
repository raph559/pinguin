// Link directly to the runtime's i386 libc, without requiring 32-bit development headers on the PC.
extern void *dlopen(const char *, int);
extern int dlclose(void *);
extern void *dlsym(void *, const char *);
extern char *dlerror(void);
extern int puts(const char *);
extern void exit(int) __attribute__((noreturn));

__attribute__((force_align_arg_pointer)) void _start(void) {
    void *module = dlopen("libsoftokn3.so", 2 /* RTLD_NOW */);
    if (!module || !dlsym(module, "C_GetFunctionList")) {
        puts(dlerror());
        puts("nss32: cannot load softokn");
        exit(1);
    }
    dlclose(module);
    void *nss = dlopen("libnss3.so", 2);
    int (*init)(const char *) = nss ? dlsym(nss, "NSS_InitReadWrite") : 0;
    if (!init || init("sql:/tmp/pinguin-fex/nssdb")) {
        puts("nss32: cannot initialize NSS");
        exit(1);
    }
    puts("nss32: ok");
    exit(0);
}
