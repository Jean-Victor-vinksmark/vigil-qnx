/* Codelab step 1 (docs/CODELAB.md). */
#include <stdio.h>
#include <sys/utsname.h>

int main(void)
{
    struct utsname u;
    uname(&u);
    printf("hello from %s %s on %s\n", u.sysname, u.release, u.machine);
    return 0;
}
