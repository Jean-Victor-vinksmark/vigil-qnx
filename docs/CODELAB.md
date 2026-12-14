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

> Every output below was copied from a real run: QNX SDP 8.0, QEMU 8.2 with KVM, 4 vCPUs, on 2026-12-10. The code of each step is in [`docs/codelab/`](codelab/), and it compiles with `qcc -Wall -Wextra` without a warning.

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
   mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ssh-ident=$HOME/.ssh/id_ed25519.pub
   mkqnximage --run
   ```

   `--ssh-ident` installs your public key for `root`, so `ssh` and `scp` work without a password. If you have no key yet: `ssh-keygen -t ed25519`. Check `mkqnximage --help` for the other options of your SDP version.

   **Pitfall:** `mkqnximage --run` connects the VM to a network bridge, which needs `sudo` the first time (`qemu-bridge-helper`). Without `sudo`, start QEMU yourself with user-mode networking and forward SSH to port 2222:

   ```sh
   qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 1G -overcommit cpu-pm=on \
     -kernel output/ifs.bin -drive file=output/disk-qemu,format=raw,if=ide \
     -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22 -device virtio-net-pci,netdev=net0 \
     -display none -serial file:output/serial.log -pidfile output/qemu.pid -daemonize
   ssh -p 2222 root@127.0.0.1          # scp needs -P 2222 -O
   ```

   `-overcommit cpu-pm=on` keeps the virtual CPUs awake on the host. Without it, the guest sometimes gets its timer interrupt several milliseconds late, which shows up as jitter in steps 4 and 5 and is not QNX's fault.

   **To stop the VM** when you are done, from `~/qnx-vm` on your PC:

   ```sh
   kill $(cat output/qemu.pid)
   ```

   If you started it with `mkqnximage --run`, there is no `qemu.pid`: use `pkill -f qemu-system-x86_64` instead, which stops every QEMU VM of your user.

   This is like pulling the plug, so first copy off the VM any file you want to keep. To start it again, run the same command as the first time.

   **The commands below assume user-mode networking** (`-P 2222` and `127.0.0.1`). With `mkqnximage --run`, the VM has its own address: drop `-P 2222` and use that address instead of `127.0.0.1` in every `ssh` and `scp`.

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
   scp -O -P 2222 hello root@127.0.0.1:/tmp/
   # on the target:
   /tmp/hello
   ```

**Expected:**

```
hello from QNX 8.0.0 on x86pc
```

`x86pc` is QNX's name for the x86_64 PC board, the same name `uname -a` shows.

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
qcc -Vgcc_ntox86_64 -o hello-rm hello-rm.c && scp -O -P 2222 hello-rm root@127.0.0.1:/tmp/
# on the target:
/tmp/hello-rm &
cat /dev/hello
ls -l /dev/hello
slay hello-rm        # kill the driver...
ls -l /dev/hello     # ...and the path is gone; the system is fine
```

**Expected:** `cat` prints `hello from a resource manager`. After `slay`, `ls` reports that `/dev/hello` doesn't exist.

```
# cat /dev/hello
hello from a resource manager
# ls -l /dev/hello
cr--r--r--  1 root root 0,   1 2026-12-10 21:29 /dev/hello
# slay hello-rm
# ls -l /dev/hello
ls: /dev/hello: No such file or directory
```

**In Vigil:** [`src/sensor-rm/main.c`](../src/sensor-rm/main.c) is the same skeleton. `io_read` returns a human-readable snapshot of the vitals, so `cat /dev/vigil/vitals` works during the demo.

---

## Step 3: A typed binary API with `devctl()`

**Goal:** let clients fetch a binary struct from the driver with one call, without parsing any text.

You don't write a driver in this step. `sensor-rm`, Vigil's real driver, already has the `devctl()` code: parts 1 and 2 show you how it works, then you build it and call it from a small client. Your `hello-rm.c` from step 2 does not change.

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

**2. Handle it in the driver.** This is a simplified extract of [`src/sensor-rm/main.c`](../src/sensor-rm/main.c), to read, not to type. The driver has an `io_devctl` handler next to its `io_read`, and registers it in `main()` with `io_funcs.devctl = io_devctl;`:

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

The full client is [`docs/codelab/devctl-client.c`](codelab/devctl-client.c). It calls `devctl()` five times, 4 ms apart, against the real `sensor-rm`.

**4. Build and run both.** On your PC, get the repository, build the driver and the client, and copy them to the target:

```sh
git clone https://github.com/Jean-Victor-vinksmark/vigil-qnx.git && cd vigil-qnx
make build/x86_64/sensor-rm
qcc -Vgcc_ntox86_64 -Iinclude -o devctl-client docs/codelab/devctl-client.c
scp -O -P 2222 build/x86_64/sensor-rm devctl-client root@127.0.0.1:/tmp/
```

On the target, start the driver first, then the client:

```sh
/tmp/sensor-rm &
sleep 1              # let it register /dev/vigil/vitals
/tmp/devctl-client
cat /dev/vigil/vitals
slay sensor-rm       # step 6 starts its own
```

**Expected:** each call prints a new `seq` and an ECG value. Your numbers will differ.

```
# /tmp/devctl-client
seq=459522 ecg=-97 uV
seq=459523 ecg=-131 uV
seq=459524 ecg=-105 uV
seq=459526 ecg=-114 uV
seq=459527 ecg=-104 uV
# cat /dev/vigil/vitals
seq=459529 ecg_uv=-139 spo2=98.5% resp=16 bp=120/80
```

`seq` jumps from 459524 to 459526: `usleep(4000)` plus the call took a bit more than one 4 ms sample period. `vitals-core` doesn't sleep, it uses the timer of step 4.

**Pitfall:** `open: No such file or directory` means that `sensor-rm` is not running: `/dev/vigil/vitals` only exists while its driver does.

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
    timer_settime(timer, 0, &its, NULL);
    uint64_t expected = 0;                      /* set by the first tick */

    /* 3. Wait for each tick and measure the lateness. */
    uint64_t worst = 0, missed = 0;
    for (unsigned ticks = 1;; ticks++) {
        struct _pulse p;
        MsgReceivePulse(chid, &p, sizeof p, NULL);
        if (p.code != PULSE_TICK)
            continue;

        uint64_t t = now_ns();
        if (expected == 0)                   /* anchor on the first tick: the */
            expected = t;                    /* timer fires on the clock's phase */
        int over = timer_getoverrun(timer);  /* expirations merged into */
        if (over > 0) {                      /* this pulse: never run    */
            missed   += (uint64_t)over;
            expected += (uint64_t)over * PERIOD_NS;
        }
        if (t < expected)                    /* earlier than the grid: the */
            expected = t;                    /* grid was late, move it back */
        uint64_t late = t - expected;
        if (late > worst)  worst = late;
        if (late > PERIOD_NS) {              /* a whole period late: count */
            missed  += late / PERIOD_NS;     /* the skipped slots once and */
            expected = t;                    /* restart the grid from here */
        }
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

**Run it.** The same code is in [`docs/codelab/loop.c`](codelab/loop.c). From the root of the repository:

```sh
qcc -Vgcc_ntox86_64 -o loop docs/codelab/loop.c && scp -O -P 2222 loop root@127.0.0.1:/tmp/
# on the target (Ctrl-C to stop):
/tmp/loop
```

**Expected:** one line per second, with a jitter of a few tens of microseconds and `missed=0`.

```
# /tmp/loop
worst_jitter=51 us missed=0
worst_jitter=38 us missed=0
worst_jitter=39 us missed=0
worst_jitter=38 us missed=0
```

**Why it matters:** the period comes from the kernel's timer, not from your code's run time, so the loop doesn't drift. `expected` advances by exactly one period per tick, so any delay shows up in the measurement instead of being hidden.

**Three details we learned on the real target:**

- **Anchor on the first tick.** The timer fires on the phase of the system clock (1 ms ticks), not exactly 4 ms after `timer_settime()`. Our first version measured from `now_ns() + PERIOD_NS` and printed `worst_jitter=1000 us` on an idle system: a constant offset, not jitter.
- **Count overruns.** If a pulse is still waiting when the timer expires again, the kernel does not queue a second one: it merges them. `timer_getoverrun()` tells you how many expirations the pulse stands for. Ignore it and `expected` falls behind for good.
- **Restart the grid after a hiccup.** A tick more than a whole period late is counted once, with the slots it skipped, and the grid restarts from it. Otherwise a single 6 ms stall in the VM made *every* following tick look late, and `missed` grew by 250 per second forever.

**In Vigil:** [`src/vitals-core/main.c`](../src/vitals-core/main.c) is this loop, plus a `devctl()` to `sensor-rm` (step 3) on every tick. The three rules above live in [`src/vitals-core/timing.h`](../src/vitals-core/timing.h) (`tt_wake`, `tt_done`), with host tests for each case in `tests/vitals-core/test_timing.c`.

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

**Experiment.** You need a hog that really fills **every** CPU: on a 4-CPU target, a single busy process just runs on another core and the loop doesn't notice. [`docs/codelab/hog.c`](codelab/hog.c) starts one spinning thread per CPU at the default priority:

```sh
qcc -Vgcc_ntox86_64 -o hog docs/codelab/hog.c && scp -O -P 2222 hog root@127.0.0.1:/tmp/
# on the target:
/tmp/loop &
pidin -p loop                  # shows the priority: 10r (default), 50f with FIFO
/tmp/hog & sleep 10; slay hog  # every CPU busy for 10 s
slay loop
```

Do it twice: first with the `loop` from step 4 (default priority), then with the two changes above. For the second run, edit `docs/codelab/loop.c`, then build and copy it again:

```sh
qcc -Vgcc_ntox86_64 -o loop docs/codelab/loop.c && scp -O -P 2222 loop root@127.0.0.1:/tmp/
```

Our results, two runs of each on QEMU with 4 vCPUs:

| Run | Worst jitter under the hog | `missed` |
|---|---|---|
| Default priority (10, round-robin) | 3 043 µs and 4 006 µs | 0 and 1 |
| `SCHED_FIFO` 50 | 61 µs and 382 µs | 0 and 0 |

At the default priority, the loop shares its priority with the hog and waits for a time slice (1 to 4 ms), right up to its 4 ms deadline:

```
worst_jitter=56 us missed=0       <- idle
worst_jitter=231 us missed=0
worst_jitter=2010 us missed=0     <- hog starts
worst_jitter=2012 us missed=0
worst_jitter=1113 us missed=0
worst_jitter=3011 us missed=0
worst_jitter=4006 us missed=1     <- one tick missed its deadline
worst_jitter=2013 us missed=1
worst_jitter=48 us missed=1       <- hog stopped
```

At FIFO 50, nothing changes when the hog starts:

```
worst_jitter=35 us missed=0       <- idle
worst_jitter=15 us missed=0       <- hog starts
worst_jitter=21 us missed=0
worst_jitter=13 us missed=0
worst_jitter=36 us missed=0
worst_jitter=48 us missed=0
worst_jitter=21 us missed=0       <- hog stopped
```

This hog runs at the default priority on purpose. The repo also has a real-time one for the demo, [`tools/chaos/hog.c`](../tools/chaos/hog.c), started by `chaos.sh hog`: `SCHED_FIFO` at any priority up to 49, just below the loop.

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

**Run it.** Build the whole system and copy it to the target, then start the guardian:

```sh
make && scp -O -P 2222 build/x86_64/* tools/chaos/chaos.sh root@127.0.0.1:/tmp/
# on the target:
cd /tmp && ./guardian /tmp &
sleep 2              # let it start every process
slay -s KILL sensor-rm
```

**Expected:** a restart in about a millisecond.

```
guardian: sensor-rm killed (9) -> restarted pid=401735703 in 0.907 ms [restarts=1]
guardian: sensor-rm killed (9) -> restarted pid=401772567 in 0.864 ms [restarts=2]
```

Over 51 kills, the restart took 0.91 ms median and 1.27 ms at worst.

**Going further: detecting hangs.** `waitpid()` only catches processes that die. A process stuck in an infinite loop is alive but useless. To catch hangs, each child sends a **heartbeat pulse** to the guardian every 100 ms, and the guardian restarts any child that stays silent for 300 ms ([ARCHITECTURE §3.4](ARCHITECTURE.md)). The QNX pieces are:

- Guardian: `name_attach(NULL, "vigil/guardian", 0)` publishes a name and gives you a channel.
- Child: `coid = name_open("vigil/guardian", 0)`, then `MsgSendPulse(coid, prio, CODE_HEARTBEAT, my_id)`. The call never blocks.
- **Pitfall:** a thread that receives a pulse runs at the pulse's priority. If a low-priority child sends its heartbeats at its own priority, it drags the guardian's thread down with it. Send every heartbeat at the same high priority.
- **Pitfall:** do not send the pulse from a thread that beats on its own: it would keep beating next to a stuck main loop. Send it only if the main loop has turned since the last one.
- **Pitfall:** a server created with `name_attach()` also receives `_IO_CONNECT` messages, which it must answer with `MsgReply(rcvid, EOK, NULL, 0)`, and system pulses such as `_PULSE_CODE_DISCONNECT`. Handle them, or clients block in `name_open()`.

**In Vigil:** the child's side is [`include/vigil/heartbeat.h`](../include/vigil/heartbeat.h), the guardian's side is `watch_thread` in `src/guardian/main.c`. [`watch.h`](../src/guardian/watch.h) lists the silences that are *not* hangs, for example a process starved by a CPU hog.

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

Start the guardian with `./guardian -r 100 /tmp &` first. By default it treats a process that dies more than 5 times in 10 seconds as broken: it waits longer and longer between two restarts, then gives up. That is what you want in real life, not during a kill storm.

Watch `vitals-core`'s output while they run. The whole demo rests on this one number:

```
vitals-core: hr= 72 bpm  spo2=98.5%  alarm=none    worst_jitter=   34 us  exec=  49 us  missed=0  lost=1  reconnects=1  hb=0
```

That line is from right after `chaos.sh kill sensor-rm`: one sample lost while the driver restarted, one reconnection, and no missed deadline. (`hb` counts the heartbeats sent to `guardian`. It was 0 when this log was recorded, before issue #12.)

**The lesson that cost us a bug.** The first version of `vitals-core` reconnected to a dead sensor like this:

```c
while ((fd = open(VIGIL_SENSOR_PATH, O_RDONLY)) == -1)
    sleep(1);                   /* inside the 4 ms loop! */
```

Killing `sensor-rm` then froze the loop for a whole second, about 250 missed ticks. The priorities were right, but the loop blocked itself. The fix (issue #37): **never block in the critical loop.** Everything that can block now lives in a helper thread:

- `devctl()` is armed with `TimerTimeout()` (`sensor_fetch`): a driver that answers late costs 1 ms, not the loop. Beware of the limit: a resource manager's channel has `_NTO_CHF_UNBLOCK`, so a driver frozen as a whole (`SIGSTOP`) still holds its client, whatever the timeout ([VITALS-CORE.md](VITALS-CORE.md) §5).
- On error, the loop does not reopen the device itself. `open()` and `close()` talk to the path manager and to the driver, and can block. Instead, `sensor_drop()` hands the dead fd to the *link* thread with an asynchronous `MsgSendPulse()` and carries on, holding the last good sample.
- The link thread (`link_thread`) reconnects as soon as `guardian` has restarted the driver.
- Ticks without a sample are counted in `lost`, separately from `missed`. The loop stays on time, and the data gap is visible on its own.

The same rule applies to everyone who talks to a process that may die: `anomaly` sends its events to `telemetry` from its own thread, with a 1 ms `TimerTimeout()` too.

**Results** on QEMU (4 vCPUs), whole system started by `guardian`, read once per second with `core-probe` (raw logs in [`docs/logs/codelab/`](logs/codelab/)):

| Fault | `missed` | Worst jitter | Restart time | Samples lost |
|---|---|---|---|---|
| None (baseline, 20 s) | 0 | 2 287 µs (one spike; usually under 150 µs) | n/a | 0 |
| `chaos.sh kill sensor-rm` | 0 | 113 µs | 0.91 ms | 1 |
| `chaos.sh storm 50` | 0 | 89 µs | 0.91 ms median, 1.27 ms max | 74 (about 1.5 per kill) |
| `hog.c` on all 4 CPUs, 20 s | 0 | 450 µs | n/a | 0 |
| AI crash / AI spin | see [ISOLATION.md](ISOLATION.md) | | | |

The baseline spike comes from the VM, not from the load: it happened with nothing running, and the loop stayed well inside its 4 ms slot.

---

## What you built

- A driver as an **unprivileged process** that can crash and come back (resource manager)
- A **typed, synchronous** API with no parsing (`devctl`)
- A loop **driven by the kernel's timer** that measures itself (pulses)
- **Isolation by priority**: optional work can't delay critical work (`SCHED_FIFO`, priority inheritance)
- **Recovery in about a millisecond** (supervision)
- **Proof** under fault injection (chaos)

These patterns are what QNX is built for: medical devices, cars, robots, wherever a missed deadline is not an option. The full Vigil system is in this repository: start from the [README](../README.md).
