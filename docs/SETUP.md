# Setup

> Everyone on the team should finish this on day 1. Tick your name in the table at the bottom when you can build and run `sensor-rm` on a target.

## 1. QNX account and free license

1. Create a myQNX account at <https://www.qnx.com>.
2. Request the free **QNX Everywhere** non-commercial license. This is the license meant for hackathons, students and hobbyists.
3. Install **QNX Software Center**, sign in, and install **QNX SDP 8.0** using that license.

## 2. Toolchain

```sh
source ~/qnx800/qnxsdp-env.sh      # adds qcc, mkqnximage, etc. to PATH
qcc -V                              # should list gcc_ntox86_64 and gcc_ntoaarch64le
```

Add the `source` line to your shell profile if you like.

## 3. Target option A: QEMU (no hardware, recommended for everyone)

The SDP ships `mkqnximage`, which builds a ready-to-boot QEMU image:

```sh
mkdir -p ~/vigil-vm && cd ~/vigil-vm
mkqnximage --type=qemu --arch=x86_64 --cpu=4 --ssh-ident=$HOME/.ssh/id_ed25519.pub --build
```

Start it with QEMU's user-mode network: no `sudo`, and two ports of the VM are forwarded to your PC, SSH (2222) and `telemetry` (7070):

```sh
qemu-system-x86_64 -enable-kvm -cpu host -smp 4 -m 1G -overcommit cpu-pm=on \
  -kernel output/ifs.bin -drive file=output/disk-qemu,format=raw,if=ide \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22,hostfwd=tcp:127.0.0.1:7070-:7070 \
  -device virtio-net-pci,netdev=net0 \
  -display none -serial file:output/serial.log -daemonize
ssh -p 2222 root@127.0.0.1
```

(`mkqnximage --run` also works, but it connects the VM to a network bridge, which needs `sudo` the first time. The VM then has its own address: use it instead of `127.0.0.1`.)

> Check the exact flags with `mkqnximage --help`, since they may differ between SDP updates. Update this file if they do.

Copy the binaries over with `scp -O -P 2222 build/x86_64/* tools/chaos/chaos.sh root@127.0.0.1:/tmp/`. `chaos.sh` needs the `hog` binary next to it.

## 4. Target option B: Raspberry Pi 5

1. Download the QNX 8.0 Raspberry Pi 5 quick-start image from the QNX Everywhere portal.
2. Flash it to a microSD card (Raspberry Pi Imager or `dd`) and boot the Pi.
3. Build with `make ARCH=aarch64le` and `scp` `build/aarch64le/*` to the Pi.

## 5. Build and run

```sh
make                     # or: make ARCH=aarch64le
# on the target:
cd /tmp && ./guardian /tmp &
cat /dev/vigil/vitals
```

You should see `vitals-core` printing one line per second, with `missed=0`.

To run `chaos.sh storm` or `chaos.sh demo`, start it with `./guardian -r 100 /tmp > /tmp/guardian.log 2>&1 &` (the demo reads that log to print its summary). By default `guardian` slows down, then gives up on a process that dies more than 5 times in 10 s.

From your PC, `telemetry` streams everything as JSON lines, and the dashboard draws it:

```sh
nc 127.0.0.1 7070                # raw stream, Ctrl-C to leave
node dashboard/bridge.js         # then open http://localhost:8080/
```

## 6. Without QNX (for portable parts only)

```sh
make host
./build/host/guardian build/host
```

## Who's ready?

| Member | SDP installed | QEMU boots | `sensor-rm` runs |
|---|---|---|---|
| Jean-Victor | ☐ | ☐ | ☐ |
| Yanis | ☐ | ☐ | ☐ |
| Shalom | ☑ | ☑ | ☑ |
| Darel | ☐ | ☐ | ☐ |
| Raoul | ☐ | ☐ | ☐ |
