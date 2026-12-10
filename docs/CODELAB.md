# Codelab: build a self-healing real-time system on QNX 8.0

In seven steps of about 10 minutes each, you build the core of **Vigil**, a patient monitor whose heartbeat loop keeps running on time while you crash everything around it. Each step ends with something you can run, and links to the matching file in this repository.

| Step | You learn | Repo file |
|---|---|---|
| 1 | Boot QNX 8.0 in QEMU and run your first binary | [`Makefile`](../Makefile), [SETUP.md](SETUP.md) |
| 2 | Write a **resource manager**: your own `/dev/...` path | [`src/sensor-rm/main.c`](../src/sensor-rm/main.c) |
| 3 | Add a typed binary API with **`devctl()`** | [`include/vigil/protocol.h`](../include/vigil/protocol.h) |
| 4 | Build a hard periodic loop with **timer pulses** | [`src/vitals-core/main.c`](../src/vitals-core/main.c) |
| 5 | Use **priorities** and `SCHED_FIFO` to protect it | [`src/vitals-core/main.c`](../src/vitals-core/main.c) |
| 6 | Restart crashed processes with a **supervisor** | [`src/guardian/main.c`](../src/guardian/main.c) |
| 7 | Break everything on purpose: **chaos engineering** | [`tools/chaos/chaos.sh`](../tools/chaos/chaos.sh) |

**You need** a Linux PC (x86_64), about 10 GB of free disk, and a free QNX account. You don't need any hardware: everything runs in QEMU. You should be comfortable writing C. No QNX experience is required.

> 📸 Screenshots and terminal output from a real QEMU run will be added at each step.

---

## Step 1: Boot QNX in QEMU and run "hello"

**Goal:** a QNX 8.0 target running in QEMU, and a program you cross-compiled on Linux running on it.

1. Create a myQNX account at <https://www.qnx.com> and request the free **QNX Everywhere** license (non-commercial: students, hobbyists, hackathons).
2. Install **QNX Software Center**, sign in, and install **QNX SDP 8.0**. By default it goes in `~/qnx800`.
3. Load the toolchain in your shell:

   ```sh
   source ~/qnx800/qnxsdp-env.sh
   qcc -V          # lists the targets, including gcc_ntox86_64
   ```

4. Build and boot a QEMU image. `mkqnximage` ships with the SDP:

   ```sh
   mkdir -p ~/qnx-vm && cd ~/qnx-vm
   mkqnximage --type=qemu --arch=x86_64
   mkqnximage --run
   ```

   Check `mkqnximage --help` for the options of your SDP version (networking, number of CPUs).

5. Write `hello.c`:

   ```c
   #include <stdio.h>
   #include <sys/utsname.h>

   int main(void)
   {
       struct utsname u;
       uname(&u);
       printf("hello from %s %s on %s\n", u.sysname, u.release, u.machine);
       return 0;
   }
   ```

6. Cross-compile it on Linux with `qcc`, copy it, and run it on the target:

   ```sh
   qcc -Vgcc_ntox86_64 -o hello hello.c
   scp hello root@<vm-ip>:/tmp/
   # on the target:
   /tmp/hello
   ```

**Expected:**

```
hello from QNX 8.0.0 on x86_64
```

**What just happened:** `qcc` is QNX's compiler driver. `-V` picks the target, so the same Linux machine builds for x86_64 (QEMU) and for aarch64le (Raspberry Pi 5). In this repo, `make` builds for QEMU and `make ARCH=aarch64le` builds for the Pi.

---

## Step 2: Your first resource manager

**Goal:** expose `/dev/hello` from an ordinary user-space process, and read it with `cat`.

On QNX, drivers are not kernel code. A **resource manager** is a normal process that registers a path name and answers the messages that `open()`, `read()` and `devctl()` turn into. If it crashes, the kernel doesn't: the path simply disappears until the process is restarted. Vigil's sensor driver, `sensor-rm`, works exactly like this.

`hello-rm.c`:

```c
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
```

**Run it:**

```sh
qcc -Vgcc_ntox86_64 -o hello-rm hello-rm.c && scp hello-rm root@<vm-ip>:/tmp/
# on the target:
/tmp/hello-rm &
cat /dev/hello
ls -l /dev/hello
slay hello-rm        # kill the driver...
ls -l /dev/hello     # ...and the path is gone; the system is fine
```

**Expected:** `cat` prints `hello from a resource manager`. After `slay`, `ls` reports that `/dev/hello` doesn't exist.

**In Vigil:** [`src/sensor-rm/main.c`](../src/sensor-rm/main.c) is the same skeleton. `io_read` returns a human-readable snapshot of the vitals, so `cat /dev/vigil/vitals` works during the demo.

---

## Step 3: A typed binary API with `devctl()`

**Goal:** let clients fetch a binary struct from the driver with one call, without parsing any text.

Text is good for humans, but a 250 Hz control loop shouldn't parse strings. `devctl()` sends a command code and a buffer to the resource manager and gets a buffer back, in a single synchronous message.

**1. Define the command in a header shared by the driver and its clients.** This is [`include/vigil/protocol.h`](../include/vigil/protocol.h):

```c
#include <devctl.h>

typedef struct vigil_sample {
    uint64_t seq;
    uint64_t t_ns;
    int32_t  ecg_uv;
    /* ... */
} vigil_sample_t;

/* __DIOF: data flows From the driver to the client. */
#define DCMD_VIGIL_GET_SAMPLE  __DIOF(_DCMD_MISC, 0x01, vigil_sample_t)
```

**2. Handle it in the driver.** Add an `io_devctl` handler and set `io_funcs.devctl = io_devctl;` in `main()`:

```c
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, RESMGR_OCB_T *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, ocb);
    if (status != _RESMGR_DEFAULT)
        return status;                      /* a standard command, handled */

    switch (msg->i.dcmd) {
    case DCMD_VIGIL_GET_SAMPLE: {
        memset(&msg->o, 0, sizeof msg->o);
        vigil_sample_t *out = _DEVCTL_DATA(msg->o);   /* reply payload */
        fill_sample(out);
        msg->o.nbytes = sizeof *out;
        return _RESMGR_PTR(ctp, &msg->o, sizeof msg->o + sizeof *out);
    }
    default:
        return ENOSYS;
    }
}
```

**3. Call it from a client:**

```c
int fd = open("/dev/vigil/vitals", O_RDONLY);
vigil_sample_t s;
int rc = devctl(fd, DCMD_VIGIL_GET_SAMPLE, &s, sizeof s, NULL);
if (rc != EOK)                   /* devctl returns an errno value, not -1 */
    fprintf(stderr, "devctl: %s\n", strerror(rc));
else
    printf("seq=%llu ecg=%d uV\n", (unsigned long long)s.seq, s.ecg_uv);
```

**Expected:** each call prints a new `seq` and an ECG value.

**Pitfall:** `devctl()` returns `EOK` (0) or an error number. It does **not** return -1 and set `errno` like `read()` does.

**In Vigil:** [`src/sensor-rm/main.c`](../src/sensor-rm/main.c) (`io_devctl`) on the driver side. On the client side, `vitals-core` and `anomaly` each open **their own** connection, so the critical loop never waits behind the AI.

---

## Step 4: A hard periodic loop with timer pulses

**Goal:** wake up exactly every 4 ms (250 Hz), and measure how late each wake-up is.

`sleep()`-based loops drift: every iteration adds its own run time. The idiomatic QNX approach is a kernel timer that delivers a **pulse**, a tiny fixed-size message that never blocks the sender, to a channel your thread waits on.

```c
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>

#define PERIOD_NS   4000000ull                  /* 4 ms = 250 Hz */
#define PULSE_TICK  (_PULSE_CODE_MINAVAIL + 0)

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

int main(void)
{
    /* 1. A channel to receive on, and a connection to it for the timer. */
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);

    /* 2. A timer that sends a pulse to that connection. */
    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, SIGEV_PULSE_PRIO_INHERIT, PULSE_TICK, 0);
    timer_t timer;
    timer_create(CLOCK_MONOTONIC, &ev, &timer);

    struct itimerspec its = {
        .it_value    = { 0, PERIOD_NS },
        .it_interval = { 0, PERIOD_NS },
    };
    uint64_t expected = now_ns() + PERIOD_NS;
    timer_settime(timer, 0, &its, NULL);

    /* 3. Wait for each tick and measure the lateness. */
    uint64_t worst = 0, missed = 0;
    for (unsigned ticks = 1;; ticks++) {
        struct _pulse p;
        MsgReceivePulse(chid, &p, sizeof p, NULL);
        if (p.code != PULSE_TICK)
            continue;

        uint64_t t = now_ns();
        uint64_t late = t > expected ? t - expected : 0;   /* unsigned! */
        if (late > worst)  worst = late;
        if (late > PERIOD_NS) missed++;      /* a whole period late */
        expected += PERIOD_NS;

        if (ticks % 250 == 0) {              /* once per second */
            printf("worst_jitter=%llu us missed=%llu\n",
                   (unsigned long long)(worst / 1000),
                   (unsigned long long)missed);
            worst = 0;
        }
    }
}
```

**Expected:** one line per second, with a jitter of a few tens of microseconds and `missed=0`.

> 📸 Add a capture of the output on QEMU here.

**Why it matters:** the period comes from the kernel's timer, not from your code's run time, so the loop doesn't drift. `expected` advances by exactly one period per tick, so any delay shows up in the measurement instead of being hidden.

**In Vigil:** [`src/vitals-core/main.c`](../src/vitals-core/main.c) is this loop, plus a `devctl()` to `sensor-rm` (step 3) on every tick.

---

## Step 5: Priorities and `SCHED_FIFO`

**Goal:** see the loop from step 4 degrade under CPU load, then make it immune.

Add this at the start of `main()`:

```c
#include <pthread.h>
#include <sched.h>

struct sched_param sp = { .sched_priority = 50 };
pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
```

Also pass `50` instead of `SIGEV_PULSE_PRIO_INHERIT` in `SIGEV_PULSE_INIT`, so the timer pulse itself is delivered at priority 50.

**Experiment.** Run the loop, then start a CPU hog next to it:

```sh
/tmp/loop &
pidin -p loop                  # shows the priority, e.g. 50f (FIFO)
/tmp/chaos.sh hog 20           # burns the CPU for 20 s
```

Do it twice: first without the `pthread_setschedparam` call (default priority), then with it.

| Run | Worst jitter under the hog | `missed` |
|---|---|---|
| Default priority | *to measure* | *to measure* |
| `SCHED_FIFO` 50 | *to measure* | *to measure* |

**Expected:** at the default priority, the hog shares the CPU with the loop, so jitter jumps and ticks can be missed. At FIFO 50, the kernel preempts the hog the moment the pulse arrives, and the jitter stays where it was.

**Rule of thumb:** give the critical loop a high **fixed** priority (`SCHED_FIFO`). Run anything optional (UI, AI, logging) at a lower priority. QNX's message passing also does **priority inheritance**: when the loop sends a `devctl()` to `sensor-rm`, the driver serves the request at the loop's priority, so a low-priority client can't delay it.

**In Vigil:** `vitals-core` runs at FIFO 50 and `anomaly` at OTHER 10. [ARCHITECTURE.md §2](ARCHITECTURE.md) lists all the priorities.

---

## Step 6: Supervision: restart what crashes

**Goal:** a supervisor that restarts any crashed process within a millisecond, and reports how long the restart took.

On a microkernel, a crashed driver is just a dead process, so recovery means starting it again. The core of [`src/guardian/main.c`](../src/guardian/main.c) is about twenty lines of plain POSIX:

```c
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;

static pid_t start(const char *path)
{
    pid_t pid;
    char *argv[] = { (char *)path, NULL };
    if (posix_spawn(&pid, path, NULL, NULL, argv, environ) != 0)
        return -1;
    return pid;
}

/* ... start every child, then: */
for (;;) {
    int status;
    pid_t dead = waitpid(-1, &status, 0);   /* blocks until a child dies */
    double t0 = now_ms();
    /* find which child it was, then: */
    child->pid = start(child->path);
    printf("%s killed (%d) -> restarted in %.3f ms\n",
           child->name, WTERMSIG(status), now_ms() - t0);
}
```

**Run it:**

```sh
cd /tmp && ./guardian /tmp &
slay -s KILL sensor-rm
```

**Expected:**

```
guardian: sensor-rm killed (9) -> restarted pid=... in 0.4xx ms [restarts=1]
```

> 📸 Add a capture of the output on QEMU here.

**Going further: detecting hangs.** `waitpid()` only catches processes that die. A process stuck in an infinite loop is alive but useless. To catch hangs, each child sends a **heartbeat pulse** to the guardian every 100 ms, and the guardian restarts any child that stays silent for 300 ms ([ARCHITECTURE §3.4](ARCHITECTURE.md)). The QNX pieces are:

- Guardian: `name_attach(NULL, "vigil/guardian", 0)` publishes a name and gives you a channel.
- Child: `coid = name_open("vigil/guardian", 0)`, then `MsgSendPulse(coid, prio, CODE_HEARTBEAT, my_id)`. The call never blocks.
- **Pitfall:** a server created with `name_attach()` also receives `_IO_CONNECT` messages, which it must answer with `MsgReply(rcvid, EOK, NULL, 0)`, and system pulses such as `_PULSE_CODE_DISCONNECT`. Handle them, or clients block in `name_open()`.

This lands in Vigil with issue #12 (W3).

---

## Step 7: Chaos engineering

**Goal:** break everything on purpose while the critical loop keeps its deadline, and prove it with numbers.

[`tools/chaos/chaos.sh`](../tools/chaos/chaos.sh) injects the faults:

```sh
./chaos.sh kill sensor-rm      # the driver dies, guardian restarts it
./chaos.sh storm 50            # ...fifty times in a row
./chaos.sh hog 20              # a CPU hog in a non-critical process
slay -s USR1 anomaly           # the AI segfaults (see ISOLATION.md)
slay -s USR2 anomaly           # the AI spins on every CPU
```

Watch `vitals-core`'s output while they run. The whole demo rests on this one number:

```
vitals-core: hr= 72 bpm  spo2=98.5%  alarm=none    worst_jitter=   41 us  exec=  12 us  missed=0  lost=0  reconnects=0  hb=250
```

**The lesson that cost us a bug.** The first version of `vitals-core` reconnected to a dead sensor like this:

```c
while ((fd = open(VIGIL_SENSOR_PATH, O_RDONLY)) == -1)
    sleep(1);                   /* inside the 4 ms loop! */
```

Killing `sensor-rm` then froze the loop for a whole second, about 250 missed ticks. The priorities were right, but the loop blocked itself. The fix (issue #37): **never block in the critical loop.** Everything that can block now lives in a helper thread:

- `devctl()` is bounded by `TimerTimeout()` (`sensor_fetch`): a hung driver costs at most 1 ms, not the loop.
- On error, the loop does not reopen the device itself. `open()` and `close()` talk to the path manager and to the driver, and can block. Instead, `sensor_drop()` hands the dead fd to the *link* thread with an asynchronous `MsgSendPulse()` and carries on, holding the last good sample.
- The link thread (`link_thread`) reconnects as soon as `guardian` has restarted the driver.
- Ticks without a sample are counted in `lost`, separately from `missed`. The loop stays on time, and the data gap is visible on its own.

The same rule applies to everyone who talks to a process that may die: `anomaly` sends its events to `telemetry` from its own thread, with a 1 ms `TimerTimeout()` too.

**Results**

| Fault | `missed` | Worst jitter | Restart time |
|---|---|---|---|
| None (baseline) | *to measure* | *to measure* | n/a |
| `kill sensor-rm` | *to measure* | *to measure* | *to measure* |
| `storm 50` | *to measure* | *to measure* | *to measure* |
| CPU hog | *to measure* | *to measure* | n/a |
| AI crash / AI spin | see [ISOLATION.md](ISOLATION.md) | | |

---

## What you built

- A driver as an **unprivileged process** that can crash and come back (resource manager)
- A **typed, synchronous** API with no parsing (`devctl`)
- A loop **driven by the kernel's timer** that measures itself (pulses)
- **Isolation by priority**: optional work can't delay critical work (`SCHED_FIFO`, priority inheritance)
- **Recovery in about a millisecond** (supervision)
- **Proof** under fault injection (chaos)

These patterns are what QNX is built for: medical devices, cars, robots, wherever a missed deadline is not an option. The full Vigil system is in this repository: start from the [README](../README.md).
