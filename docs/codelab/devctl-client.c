/* Codelab step 3: read binary samples from sensor-rm with devctl() (docs/CODELAB.md).
 * Build from the repo root: qcc -Vgcc_ntox86_64 -Iinclude -o devctl-client docs/codelab/devctl-client.c */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <devctl.h>
#include "vigil/protocol.h"

int main(void)
{
    int fd = open("/dev/vigil/vitals", O_RDONLY);
    if (fd == -1) { perror("open"); return 1; }
    for (int i = 0; i < 5; i++) {
        vigil_sample_t s;
        int rc = devctl(fd, DCMD_VIGIL_GET_SAMPLE, &s, sizeof s, NULL);
        if (rc != EOK)                   /* devctl returns an errno value, not -1 */
            fprintf(stderr, "devctl: %s\n", strerror(rc));
        else
            printf("seq=%llu ecg=%d uV\n", (unsigned long long)s.seq, s.ecg_uv);
        usleep(4000);
    }
    return 0;
}
