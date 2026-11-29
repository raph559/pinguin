// Mojang's Java 8 for Linux has a `java` program linked at the fixed address 0x400000, which iOS never gives. This is
// the same small program (the JDK's main.c: everything is in JLI_Launch of libjli), linked position independent. It
// stands in the JRE's bin folder, where libjli finds the JRE from the program's own path.
#include <dlfcn.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef int (*launch_function)(int argc, char **argv, int jargc, const char **jargv, int appclassc,
                               const char **appclassv, const char *fullversion, const char *dotversion,
                               const char *pname, const char *lname, unsigned char javaargs, unsigned char cpwildcard,
                               unsigned char javaw, int ergo);

int main(int argc, char **argv) {
    char path[PATH_MAX], library[PATH_MAX];
    ssize_t length = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (length <= 0) return perror("java launcher"), 1;
    path[length] = 0;
    char *slash = strrchr(path, '/');
    if (!slash) return fprintf(stderr, "java launcher: %s has no folder\n", path), 1;
    *slash = 0;
    if (snprintf(library, sizeof(library), "%s/../lib/amd64/jli/libjli.so", path) >= (int)sizeof(library))
        return fprintf(stderr, "java launcher: the path is too long\n"), 1;
    void *jli = dlopen(library, RTLD_NOW | RTLD_GLOBAL);
    launch_function launch = jli ? (launch_function)dlsym(jli, "JLI_Launch") : NULL;
    if (!launch) return fprintf(stderr, "java launcher: %s\n", dlerror()), 1;
    // The version is the runtime's (8u202); no extra arguments of a launcher's own, class path wildcards as java's.
    return launch(argc, argv, 0, NULL, 0, NULL, "1.8.0_202-b08", "1.8", "java", "openjdk", 0, 1, 0, 0);
}
