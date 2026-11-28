# Run Symbian on your own Linux phone (postmarketOS)

The idea: if your phone runs mainline Linux and its bootloader is open, it can probably run Symbian. Not
emulated: the phone's own CPU runs the Symbian ROM's ARM code directly. Our EKA2 kernel ("hosted EKA2") is
an ordinary Linux program there, and the GPU draws through Mesa. The phone becomes, say, a Nokia 808 PureView
with Belle FP2 that boots straight into Symbian, with touch, keys, sound and fast 3D.

**Tested on exactly one phone: the Google Pixel 3a (sargo) with postmarketOS.** Everything about other phones
below is an educated guess.

You need your own firmware (the 808's flash files, or an N95's). We don't ship ROMs or drive images, and never
will.

## What your phone needs

- **A CPU that runs 32-bit ARM code (AArch32) in user mode.** Symbian is 32-bit ARM and we run it directly.
  Most arm64 phones up to about 2021 can (Cortex-A53, A55, A72, A73, A75, A76, A77, A78). Newer big cores
  dropped it (Cortex-X2/X3, A715 and later; Pixel 7 and newer, recent Snapdragon 8 Gen 2+ flagships). See
  "Newer phones" below.
- **A Linux kernel with 32-bit support** (`CONFIG_COMPAT`), seccomp filters, memfd. postmarketOS mainline kernels
  have them. `./run.sh check` tells you.
- **A GPU with real Mesa acceleration**: OpenGL ES 3 through EGL and GBM on KMS. In practice Qualcomm Adreno
  (freedreno), ARM Mali Midgard/Bifrost/Valhall (panfrost/panthor) and Vivante (etnaviv, weaker). Software
  rendering (llvmpipe) technically works but is too slow to enjoy.
- **A touchscreen with multitouch** (any normal capacitive panel), Power and Volume keys.
- **~2 GB RAM**, a few GB of storage (the 808's drive images are 8.6 GB, but sparse: ~1 GB really used).
- **USB networking** to your PC (postmarketOS has it by default) for ssh while you set things up.

How to tell if your phone might work: look it up on the postmarketOS wiki. If its "mainline" page says the GPU
(3D acceleration) and the display work, and the SoC is from the list above, give it a go. Qualcomm Snapdragon
835/845/670/660/636/625/7xx with mainline support, Rockchip RK3399/RK3566/RK3588, NXP i.MX8M are the families
to look for.

### Phones that probably work (if the bootloader is unlocked) [guesses, untested]

| Phone | Year | SoC / GPU | Note |
|---|---|---|---|
| Google Pixel 3a | 2019 | Snapdragon 670 / Adreno 615 | **tested, works** |
| OnePlus 6 / 6T | 2018 | Snapdragon 845 / Adreno 630 | very good pmOS support |
| Xiaomi Poco F1 | 2018 | Snapdragon 845 / Adreno 630 | very good pmOS support |
| SHIFT6mq | 2020 | Snapdragon 845 / Adreno 630 | mainline-first phone |
| Fairphone 4 | 2021 | SM7225 (Snapdragon 750G) / Adreno 619 | |
| Fairphone 5 | 2023 | QCM6490 / Adreno 643 | Cortex-A78 + A55: still 32-bit capable |
| Xiaomi Redmi Note 5 / Mi A1-A2 class | 2017-18 | Snapdragon 625/636/660 / Adreno 5xx | slower cores, should be fine |
| PinePhone Pro | 2022 | RK3399S / Mali-T860 (panfrost) | |
| Librem 5 | 2020 | i.MX8MQ / Vivante GC7000 (etnaviv) | GPU is the weak spot |
| Google Pixel 3 / 3 XL | 2018 | Snapdragon 845 / Adreno 630 | mainline less complete than the 3a |
| Samsung Galaxy S9 (Snapdragon models) | 2018 | Snapdragon 845 / Adreno 630 | |

Probably not: the original PinePhone (Mali-400, OpenGL ES 2 only), anything without working 3D in mainline,
Pixel 7 and newer (no 32-bit; see below).

## Newer phones (arm64 only)

Phones whose cores can't run 32-bit ARM need the ROM's code translated: a JIT (dynarmic-style, per block)
first, then ahead-of-time translation of the ROM for speed. It's designed, not built:
[docs/hosted-eka2/future.md](hosted-eka2/future.md), section 6 "CPUs without AArch32". Same goes for x86-64
and Apple silicon.

## Steps (as done on the Pixel 3a)

### 1. Install postmarketOS (PC)

Get `pmbootstrap`, `fastboot` and `adb`. For a Pixel, download Google's factory image first: it's your way back
to Android (`flash-all.sh`). Unlock the bootloader (`fastboot flashing unlock`, wipes the phone).

```
pmbootstrap init          # vendor google, device sargo, UI phosh (any UI is fine: we turn it off later)
                          # extra packages: see step 3 (you can add them here already)
pmbootstrap install
# phone in fastboot mode (power off, hold Volume down + Power), cable in:
pmbootstrap flasher flash_rootfs
pmbootstrap flasher flash_kernel
fastboot reboot
```

Details and the netboot way that keeps Android: [docs/hosted-eka2/pixel-3a.md](hosted-eka2/pixel-3a.md).

### 2. SSH over USB

postmarketOS brings up USB networking: the phone is `172.16.42.1`. If your PC's new USB network interface
gets no address, give it `172.16.42.2/24` by hand. On the phone (its terminal app):

```
sudo apk add openssh && sudo systemctl enable --now sshd
```

From the PC: `ssh-copy-id user@172.16.42.1`, then `ssh user@172.16.42.1`. For scripted deploys, passwordless
sudo helps: `echo 'user ALL=(ALL) NOPASSWD: ALL' | sudo tee /etc/sudoers.d/90-qembian` (your call).

### 3. Packages on the phone

What the Pixel has, minus the phosh apps. The first line is required: the GL server is built on the phone,
against its own Mesa.

```
sudo apk add gcc g++ make musl-dev pkgconf patch bash python3 rsync glib-dev libepoxy-dev mesa-dev mesa-egl mesa-gles
sudo apk add evtest kmscube mesa-utils libdrm-tests      # handy: test touch, KMS and GL on their own
sudo apk add gdb strace linux-tools htop sysstat         # only if you want to debug
```

Quick sanity checks: `kmscube` (stop the UI first: `sudo systemctl stop greetd`) should spin a cube on the
panel; `evtest` should show your touchscreen with `ABS_MT_SLOT`.

### 4. Build the phone bundle (PC)

Set up this repository as the README says, import your firmware (`tools/fw/store.py import`, see
[docs/adding-a-device.md](adding-a-device.md)), build the ROM and the bundle:

```
python3 tools/device.py build nokia-808-rm807
python3 tools/hosted/device-bundle.py --rom nokia-808-rm807      # -> build/hosted/bundle/nokia-808-rm807/
```

The bundle has the hosted kernel (`t/kn_efile`, a 32-bit ARM Linux program), the ROM, the drive seeds, the GL
server's sources and `run.sh`. It contains your firmware: keep it to yourself.

### 5. Copy it to the phone

```
rsync -aS build/hosted/bundle/nokia-808-rm807/ user@172.16.42.1:qembian/808/     # -S: keep the drives sparse
rsync -a tools/hosted/pixel/ user@172.16.42.1:qembian-setup/
```

### 6. Build the GL server there, check, run once

```
ssh user@172.16.42.1
cd ~/qembian/808
sudo ./run.sh build-gl          # builds syvg + glserver against the phone's Mesa (a few minutes)
sudo ./run.sh check             # 32-bit support, seccomp, kernel options
sudo systemctl stop greetd      # the panel must be free
sudo KMS=1 ./run.sh             # the 808 boots on the panel; logs: /tmp/qembian/phone.log and gl.log
```

First boot takes a minute. Ctrl-C stops it; `sudo systemctl start greetd` brings phosh back.

### 7. Make it boot into Symbian

```
cd ~/qembian-setup
sudo sh install.sh /home/user/qembian/808   # the service, qembian-mode, Power key to the phone, no suspend
sudo qembian-mode symbian                   # Symbian now and at every boot
sudo qembian-mode phosh                     # back to the Linux desktop
```

The service runs `/opt/qembian/current/run.sh` with `KMS=1`: the GL server owns the panel, the touchscreen
(multitouch) and the buttons, and sets the big CPU cores to the performance governor while the phone runs.
Logs are in `/run/qembian/`. The phone's drives live in `/var/lib/qembian/<device>/` and survive updates;
`./run.sh reset-drives` gives you a factory-fresh phone.

### Using it

- **Touch:** multitouch, up to two fingers on the 808.
- **Power:** tap = lock/unlock; hold 0.7 s = the 808's power menu.
- **Volume keys:** volume.
- **Call, Menu, End:** a strip of keys drawn under the picture (`STRIP=0` hides it).
- **Picture:** the stock 808 resolution (360x640) scaled up 3x with sharp pixels. The `res15`/`res30` firmware
  variants draw at higher resolution instead.

### Updating from the PC

`tools/hosted/pixel/pixelbench.py deploy --bundle nokia-808-rm807 --dest /home/user/qembian/808` rebuilds the
bundle, copies it and rebuilds the GL server on the phone; then `sudo systemctl restart qembian` on the phone.
(The script has the Pixel's address and our ssh key name at the top: edit them for your setup.)

## When it doesn't work

The table in [docs/hosted-eka2/pixel-3a.md](hosted-eka2/pixel-3a.md) section 5 covers the usual suspects (no
32-bit support, seccomp, a GL server that can't get a context). Look at `/run/qembian/phone.log` first, then
`gl.log`. Phone-specific workarounds we needed are listed in [docs/hacks.md](hacks.md) (Hosted EKA2, "On the
Pixel 3a's own panel"). How fast it is and why: [docs/hosted-eka2/gl-speedup-plan.md](hosted-eka2/gl-speedup-plan.md).

If you get it running on another phone, tell us what it was and what you had to change.
