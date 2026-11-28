// An ordinary dynamically linked x86-64 program for the app's FEX test: needs the PC loader and C library, starts a
// thread, prints the machine it sees and exits 7.
#include <pthread.h>
#include <stdio.h>
#include <sys/utsname.h>

static void *thread(void *arg) {
    *(int *)arg = 41;
    return NULL;
}

int main(void) {
    struct utsname u;
    uname(&u);
    int value = 0;
    pthread_t t;
    if (pthread_create(&t, NULL, thread, &value) || pthread_join(t, NULL)) return 1;
    printf("x86 with libraries: machine %s, thread result %d\n", u.machine, value + 1);
    return value == 41 ? 7 : 1;
}
