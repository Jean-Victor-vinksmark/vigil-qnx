/* Codelab step 2: /dev/hello as a resource manager (docs/CODELAB.md). */
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include <sys/neutrino.h>

static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static iofunc_attr_t          attr;

/* Called for every read() on /dev/hello. */
static int io_read(resmgr_context_t *ctp, io_read_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_read_verify(ctp, msg, ocb, NULL);
    if (status != EOK)
        return status;
    if ((msg->i.xtype & _IO_XTYPE_MASK) != _IO_XTYPE_NONE)
        return ENOSYS;

    static const char text[] = "hello from a resource manager\n";
    int len = (int)sizeof text - 1;

    /* ocb->offset tracks this open(): return EOF once everything is read. */
    if (ocb->offset >= len) {
        MsgReply(ctp->rcvid, 0, NULL, 0);
        return _RESMGR_NOREPLY;
    }
    size_t n = (size_t)(len - ocb->offset);
    if (n > msg->i.nbytes)
        n = msg->i.nbytes;
    MsgReply(ctp->rcvid, (long)n, text + ocb->offset, n);
    ocb->offset += n;
    return _RESMGR_NOREPLY;
}

int main(void)
{
    dispatch_t *dpp = dispatch_create();

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 2048;

    /* Default handlers for everything (open, stat, ...), except read. */
    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.read = io_read;
    iofunc_attr_init(&attr, S_IFCHR | 0444, NULL, NULL);

    /* Take ownership of the path name. */
    if (resmgr_attach(dpp, &rattr, "/dev/hello", _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr) == -1) {
        perror("resmgr_attach");
        return EXIT_FAILURE;
    }

    /* Receive a message, dispatch it to the right handler, repeat. */
    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        ctp = dispatch_block(ctp);
        dispatch_handler(ctp);
    }
}
