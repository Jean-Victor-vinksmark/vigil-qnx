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
mkqnximage --type=qemu --arch=x86_64 --ip=10.0.2.15
mkqnximage --run
```

> Check the exact flags with `mkqnximage --help`, since they may differ between SDP updates. Update this file if they do.

Copy the binaries over with `scp build/x86_64/* root@<vm-ip>:/tmp/`, or use the shared folder option of `mkqnximage`.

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
| Shalom | ☐ | ☐ | ☐ |
| Darel | ☐ | ☐ | ☐ |
| Raoul | ☐ | ☐ | ☐ |
