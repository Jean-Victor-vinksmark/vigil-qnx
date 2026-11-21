# Codelab: build a self-healing real-time system on QNX 8.0

> Draft outline, owned by W5. This is our entry for the *Best Codelab / Tutorial* bonus prize. Each step should take about 10 minutes and end with something the reader can run.

1. **Boot QNX in QEMU in 10 minutes.** Install the SDP, run `mkqnximage`, and get a first `hello` built with `qcc`.
2. **Your first resource manager.** Expose `/dev/hello` with `resmgr_attach`, then implement `io_read`. Readers can `cat` it.
3. **A typed binary API with `devctl`.** Define a `DCMD_*`, implement `io_devctl`, and call it from a client.
4. **A hard periodic loop with timer pulses.** Use `ChannelCreate`, `timer_create` with `SIGEV_PULSE_INIT`, and `MsgReceivePulse`, then measure jitter.
5. **Priorities and `SCHED_FIFO`.** Show what happens to jitter under a CPU hog, with and without priorities.
6. **Supervision.** Restart crashed processes with `posix_spawn` and `waitpid`, then add heartbeat pulses to catch hangs.
7. **Chaos engineering.** Kill things on purpose and prove the critical loop never misses a deadline.

Every step links to the matching file in this repository.
