# Build on Linux

This page builds the image on x86-64 Ubuntu. For a build on an Apple silicon Mac, run `tools/build-on-mac.sh check` and
`tools/build-on-mac.sh esp` instead. Common build information: [Building](https://unixnu.com/building).

## Prerequisites

| Input | Use |
| --- | --- |
| [ccmd16/UniXNU](https://github.com/ccmd16/UniXNU) at `6f346bb4616a5e04e97f7d8fbc5d6a301fb2e7f4` in `../UniXNU` | Build system. All `./unixnu` commands run there |
| 100 GB of free disk space (an estimate) | Toolchain, sources and system images |
| Any Mac with `/usr/bin/aea`, `hdiutil` and Python 3.9, once | Two small disk images that only Apple's tools create. Tested on macOS 13.0 |
| Go, and the packages that `scripts/linux/setup-toolchain.py` names | Toolchain and `usb-root` |
| macOS SDK 26.5 | Keyboard and touchpad driver, Metal bundle. See [The Metal bundle](#the-metal-bundle-gpu-addon) |

UniXNU's Linux build produces an arm64 kernel. This board needs arm64e, which the two patches in `patches/linux-host/` add.

## Build the image

1. In the UniXNU checkout, apply the host patch. Expected: no output.

   ```sh
   git apply ../UniXNU-zenbook-a14/patches/linux-host/unixnu-linux-arm64e.patch
   ```

2. Add `patches/linux-host/llvm-ptrauth-options.patch` to the toolchain's LLVM source and run `sudo scripts/linux/setup-toolchain.py`.
   Apple's kernel headers use a fourth `__ptrauth` argument, `"authenticates-null-values"`, which upstream clang does not accept.
   Do not remove the argument from the headers. Apple's kernel extensions sign null in those fields, so the kernel must do the same.
3. Install `llvm-objcopy` from the same LLVM build. Ubuntu's version 18 has no Mach-O `--globalize-symbol`. Provide a `brew` command
   that prints the toolchain's folder for `brew --prefix llvm`.
4. Unset `GITHUB_TOKEN` and `GH_TOKEN` when they are set and cannot read public repositories.
5. In this repository, create the Mac kit with `tools/pack-mac-seeds.py a14-mac-seeds.zip`. Run it on a Mac and copy back
   `a14-seeds.tar.gz`.
6. In the UniXNU checkout, resolve the configuration and the sources:

   ```sh
   ./unixnu defconfig zenbook_a14_macos_defconfig -D ../UniXNU-zenbook-a14
   ./unixnu fetch
   ./unixnu status --json
   ./unixnu tree
   ```

   Expected: the commits of `unixnu.lock`.
7. Run `tools/prepare-usb-root-linux.py TREE WORK` for the trust caches and the signed root policies. It downloads and decrypts the
   system images, which takes about 30 GB. The signing keys stay in the build tree and the kernel contains the public half, so
   generate the policies and the kernel together.
8. Generate `YogaIscSeed.h` from the Mac's `yoga-isc` with `tools/pack-yoga-isc.py`. The kernel compiles it in.
9. Set `YOGA_MACOS_SDK` to the unpacked macOS SDK, `A14_WIFI_MODULE` to the checkout described in [Wi-Fi](#wi-fi) and
   `A14_BLUETOOTH_MODULE` to the one in [Bluetooth](#bluetooth).
10. Build with `./unixnu build kernel`, then run `tools/pack-stage1-esp.py` with the options that
    `.github/workflows/stage1-kernel.yml` uses, and with `--usb-root-exe`. Expected: `zenbook-a14-usb-root-esp.zip`.
11. Continue with [Start the image in QEMU](#start-the-image-in-qemu).

`usb-root.exe` cross-compiles in `tools/usb-root` with any C compiler for Windows on Arm, for example the `ziglang` package from PyPI:

    CGO_ENABLED=1 GOOS=windows GOARCH=arm64 CC="zig cc -target aarch64-windows-gnu" \
      go build -trimpath -ldflags '-s -w' -o usb-root.exe .

The `codesign` check of six system binaries is skipped on Linux. The images and trust caches are checked against the same digests as
on a Mac.

## Host tests

Run from this repository. Expected: a line with PASS or `checks passed` for each of the 40 tests.

    for t in tests/a14-*.cpp tests/yoga-data-*.cpp; do
      g++ -std=c++20 -O1 -pthread -w -I package/yoga-usb -I package/a14-ports -I package/a14-hdmi -I package/a14-nvme -I package/a14-bluetooth -I package/a14-camera -I package/a14-video -I package/a14-wifi -I tests "$t" -o /tmp/host-test &&
        /tmp/host-test | tail -n 1
    done

`tests/yoga-isc.cpp` needs the generated `YogaIscSeed.h`. `tests/yoga-worker.py` runs by itself with `python3`.

## Start the image in QEMU

Start each new image in QEMU before writing it to a USB drive. This detects two faults that builds and hash checks do not show: a wrong
CPU subtype of the kernel entry in the prelinked file, which the loader refuses with "Load Error", and C++ member function pointers
that `iig` output calls with a wrong signature. Both fixes are in `unixnu-linux-arm64e.patch`. Rebuild `iig` with the patched
`scripts/linux/iig-port-darwin-target.patch`.

Put `esp/EFI` on a FAT32 image and start it with Ubuntu's `qemu-system-arm` and `qemu-efi-aarch64`:

    qemu-system-aarch64 -M virt,gic-version=3 -cpu neoverse-n2,pauth-impdef=on -m 11G \
      -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd \
      -drive if=pflash,format=raw,file=vars.fd -device ramfb -device qemu-xhci \
      -drive if=none,id=u,format=raw,file=esp.img -device usb-storage,drive=u \
      -nic none -display none -monitor unix:mon,server,nowait -no-reboot

- Do not use `-cpu max`. It has 52-bit addresses, and XNU stops on an assertion about them.
- With the shipped device tree the kernel stops at "CPU configuration in device tree is invalid". The A14's interrupt
  controller is missing, so UniXNU's CPU driver gives up and Apple's takes over. For a test copy only, set `/arm-io`
  `ranges` to `0, 0x08000000, 0x1000000`, `/arm-io/intc` `reg` to `0, 0x10000, 0xA0000, 0x100000` and its
  `redistributor-stride` to `0x20000`, and rename `cpu1` to `cpu7` and their `device_type`.
- Expected: the image reaches stage 10 and stops with "Yoga USB root extent missing", because the root image and the A14's
  USB controller are not there. QEMU cannot test the GPU, the root volume, or more than one core.
- **Display test:** in the test copy's `unixnu.toml`, change `native-source-storage=1` to `0` and add `a14-swap-test=1`.
  The kernel then starts the display driver and waits for a root disk. `package/yoga-usb/YogaSwapTest.h` opens the same
  user client as WindowServer and submits eleven IOSurfaces: five of other sizes, as a scaled display mode gives, and six of the panel's size, most in WindowServer's `b3a8` format. After
  each it compares every pixel of the panel's memory with the picture. Expected: `wrong pixels=0` six times and
  `Yoga swap test: pictures PASS`. The screen has no kernel text (that takes `vc-text=1`), so read the messages from memory (symbol
  `_msgbufp`), not from the screen. Then compare the screen itself: `screendump SCREEN.ppm` in the QEMU monitor, and
  `python3 tests/yoga-picture.py SCREEN.ppm RIGHT DOWN`, with the two numbers of the line `Yoga swap test: moved N times, now by RIGHT,DOWN`. Add `a14-shift=2` to move the picture at every chance instead of about every three minutes. Use this comparison and not a visual check. A build with wrong colors has passed a visual check.
- **Memory test:** the display test then takes 3 GiB of the RAM disk's pages and gives them back. Expected:
  `Yoga key test: ... PASS` (the key store answers into pages that nobody has wired), `Yoga store test: ... PASS` (the store of the Data disk, with a drive in memory) and `Yoga pool test: pages=786432 bad=0`, and `zones=` does not grow in the `Yoga memory:` lines around it. Start QEMU with
  `-m 18G` for this, so that it has the A14's high memory bank.
- **Input test:** in the same copy, change `a14-input=1` to `a14-input=2`. The kernel publishes a test keyboard and mouse and
  sends each a report. Expected: `key=0/0 move=0`, then a chain of A14InputDevice, IOHIDInterface and IOHIDEventDriver for
  each, with a `LastReportTime`. Then a test touchpad becomes a trackpad with an AppleMultitouchDevice at the end of its chain,
  a mouse while no client requests its frames, a trackpad again, and a mouse for good. The test reads the pointer events of the
  touchpad's mouse as hidd does: `A14 input test: clicks PASS` means that each click and drag came out of Apple's event driver, both
  as a trackpad and as a mouse. The I2C part has its own host test:
  `g++ -std=c++20 -I package/yoga-usb tests/a14-input.cpp -o /tmp/a14-input && /tmp/a14-input`. The same goes for `a14-usb-tune` (the USB speed settings), `a14-scale` (the
  scaling of pictures), `a14-shift` (the pixel shift), `yoga-data-telemetry` and `yoga-data-store` (saving through power cuts and drive errors) and
  `a14-boot-reads` (reading ahead at the start; for these two add `-pthread -O1 -fsanitize=address,undefined`).
- **Backup test:** `PWSH=/path/to/pwsh python3 tests/backup-mac-data.py` copies, restores and damages a file that the kernel's own store
  wrote. It needs PowerShell 7 and takes about a minute. Expected: six lines that end in `PASS`.
- **Space test:** in a build for the internal drive, add `a14-space=1`. Expected: `owner Data: N MB of the disk are not on the drive, set aside N`
  and `status 0`, and at the next start the same N after `before`.
- **Keyboard light test:** the input test also publishes the keyboard's light, sets it as macOS does, and presses F4 twice. Expected:
  `A14 input test: keyboard light PASS`. `up=` and `down=` are the presses of the brighter and the dimmer key that came out of Apple's event
  driver. `alone=2` with 5 presses each way is right in QEMU, where no program answers them. The levels, F4 and sleep
  have host tests: `tests/a14-key-light.cpp` and `tests/a14-top-row.cpp`.
- IOKit power management is on (see `patches/xnu/a14-active-event-sources.patch`). `active-event-sources=0` turns it off,
  and with it sleep.
- **Sleep test:** in the same copy, add `a14-sleep-test=5 cpus=1`. The kernel goes to sleep by itself a minute after `A14 sleep: ready` and
  wakes 5 seconds later. Expected: `A14 sleep: on`, `asked to sleep`, `saved`, then `awake by A14 timer after 5000 ms` (about) with
  `unarmed=0 core failures=0`, and the test's core works again afterwards: run the display test after it. QEMU has no lid and no
  keyboard. Their part has a host test: `g++ -std=c++20 tests/a14-sleep.cpp -o /tmp/a14-sleep && /tmp/a14-sleep`.

- **Temperature test:** in the same copy, add `a14-heat=2`. Expected: `A14 heat test: least=50 gpu=-9999 PASS`. QEMU has neither the sensors nor the fan's controller. Their part has a host test: `tests/a14-heat.cpp`. With
  `a14-heat=3` the emergency shutdown for a chip that is too hot runs 60 s after the start: `A14 power: too hot, shutting down`. Without a root volume there is no
  launchd to shut down, so 30 s later `still TOO HOT, power off` and `Yoga power: off` have to follow. QEMU has no SMC and stops there.
- **Processor speed and rest test:** in the same copy, add `a14-cpu-power=127 a14-sleep-test=5 cpus=1`. The speeds then go nowhere, but every decision
  is made and counted. The deep rest is real when the `method` of `/psci` in the test copy's device tree is `hvc`: QEMU then answers
  `CPU_SUSPEND`. Expected: `A14 CPU: PSCI rest features=0, deep rest on`, then lines with rising `changes`, `lowered` and `deep`, `refused=0`, a
  `woken per s` line for each cluster (one core in QEMU has only `timer`), `early looks` above 0 while it works, after the
  sleep `cluster rests asleep=0 refused=-2` (QEMU does not know the cluster's state), and
  the sleep and display tests pass as before. QEMU has no CPUCP. The messages to it and the decisions have a host test:
  `g++ -std=c++20 -I package/yoga-usb tests/a14-cpu-power.cpp -o /tmp/a14-cpu-power && /tmp/a14-cpu-power` (add `-fsanitize=address,undefined`).
- **Ports test:** in the same copy, add `a14-ports=2` and give QEMU a second controller: `-machine highmem-ecam=off -device qemu-xhci,id=x2
  -device usb-kbd,bus=x2.0,port=1 -device usb-mouse,bus=x2.0,port=2 -drive if=none,id=s,format=raw,file=stick.img
  -device usb-storage,bus=x2.0,port=3,drive=s`. A pass lists an `IOHIDEventDriver` for each input device and an `IOMedia` for the stick
  under `A14 ports: emulator devices=3`. Each device must have `power=2 of port's 3 below AppleUSB20XHCIPort` (`AppleUSB30XHCIPort` for the stick),
  the ports 3, 5 and 6 must read `e001203`, `e000e03` and `e000e03` (not `..63`, which is suspended), and no line may have `suspended port`:
  QEMU transfers through a suspended port, the laptop does not. The start-up of the A14's own controllers has a host test:
  `g++ -std=c++20 -I package/a14-ports tests/a14-ports.cpp -o /tmp/a14-ports && /tmp/a14-ports`.
- **USB wake test:** the ports test and the sleep test together: `a14-ports=2 a14-sleep-test=120 cpus=1` and the second controller, but without
  `usb-kbd` (`devices=2`). After `A14 sleep:
  saved, going to sleep`, wait five seconds and move the mouse in QEMU's monitor: `mouse_move 20 20`. Expected: nothing before the move, then
  `awake by A14 USB`, `remote wake`, and the same devices as before, with no `terminateDevice` and no `host controller error while halting` between.
  About 0.2 s after the wake the USB stick logs `kUSBHostReturnPipeStalled, resetting...` and is then dropped and found again (`reset API call`). That is the emulator:
  macOS asks a stick for the status of an endpoint after each wake, and QEMU 8.2's `usb-storage` does not know that request. Real sticks have to.
  With `usb-kbd` about one run in seven fails: `hardwareException ... 0x00000040`, every device lost on the way to sleep, and the mouse cannot
  wake it. macOS has a keyboard repeat its report every 24 ms, and QEMU's timer for that starts an endpoint that macOS has just stopped. To see it,
  add `-trace usb_xhci_doorbell_write -trace usb_xhci_ep_kick -trace usb_xhci_ep_stop`: an `ep_kick` after the `ep_stop` with no `doorbell_write`
  between them is QEMU's. With a `doorbell_write`, or in a log of the laptop, it is a real fault.
- **Battery test:** in the same copy, add `a14-battery=2`. The kernel then has a simulated battery, looks for it as powerd does and listens to
  its changes. Expected: two `A14 battery:` lines and `A14 battery test: found=1 told=1 PASS`. The messages have a host test:
  `g++ -std=c++20 -I package/yoga-usb tests/a14-battery.cpp -o /tmp/a14-battery && /tmp/a14-battery`.
- **HDMI test:** in the same copy, add `a14-hdmi=2`. The kernel then has a simulated screen on the second display and
  sends it four pictures as WindowServer does. Then two faster modes "fail" and another one stands in for each. Expected: `A14 HDMI test: PASS`
  three times and `modes=5 done`. With `a14-sleep-test=5 cpus=1` as well the link goes off for the sleep: `off for a sleep`,
  `back after a sleep=1` and a fourth `PASS`. The hardware part has a host test:
  `g++ -std=c++20 -I package/a14-hdmi -I package/yoga-usb tests/a14-hdmi.cpp -o /tmp/a14-hdmi && /tmp/a14-hdmi`.
- **Internal drive test:** make a drive with `python3 tests/emulator/nvme-image.py nvme.img`, note its `sha256sum`, add `a14-nvme=2` in the same
  copy and give QEMU `-machine highmem-ecam=off -drive if=none,id=n,format=raw,file=nvme.img -device nvme,serial=test,drive=n,mdts=5`. The kernel
  reads 600 pieces of many sizes, up to 24 at a time, and 60 more while the controller goes off, and then tries to write in every way
  macOS has. Expected: three partitions with `writable=0`, that hold `FAT`, `BitLocker` and `something else`, `A14 NVMe test: reads=600 of 600 bad=0` `A14 NVMe test: off=1, on again times=1` (the drive goes off after 15 s without a read, 30 s on the laptop) and `A14 NVMe test: PASS`, and the same `sha256sum` of the image afterwards.
  Do it again with blocks of 4096 bytes: `nvme-image.py nvme.img 4096` and `logical_block_size=4096,physical_block_size=4096` on the device.
  The host test sends all 65,536 possible command codes at the innermost function, and has a model of the PCIe link:
  `g++ -std=c++20 -I package/a14-nvme tests/a14-nvme.cpp -o /tmp/a14-nvme && /tmp/a14-nvme` (add `-fsanitize=address,undefined`).
- **Bluetooth test:** `a14-bluetooth=2` starts the driver on a UART that nobody answers. The kernel makes `/dev/cu.BLTH`, asks the chip for its
  version and gives up after 10 s. Expected: `A14 bluetooth: start -60`, `self-test ended` and a running system. The start itself runs on the
  build machine, see [Bluetooth](#bluetooth).

## The Metal bundle (GPU addon)

`tools/build-gpu-addon.py` builds the userspace GPU driver and the four-module trust cache. It is written for a Mac.
On Linux, `tools/gpu-addon-linux/` replaces the Xcode tools:

- **SDK:** Apple's Command Line Tools SDK package from swcdn.apple.com (the URL is in nixpkgs, `apple-sdk/metadata/versions.json`).
  26.5 works. Its payload is a pbzx archive around a cpio.
- **Linker:** the toolchain's ld64 cannot read `.tbd` files. `stub-dylibs.py OUT` turns them into stub dylibs. Put an `ld`
  first on PATH that adds `-L OUT/lib -F OUT/fw`. Write that file fresh: writing through a symlink overwrites the real ld.
- **Signing:** `codesign` signs ad hoc through `rcodesign` (`cargo install apple-codesign`), then checks every page hash.
- **Archives:** the build script repacks Mesa's archives with cctools `libtool`, because ld64 rejects the ones `ar` makes.

Also needed: Rust 1.98.0 with `rust-src`, glslang-tools, `xcrun` from UniXNU's `scripts/linux`, and `ranlib`, `strip` and
`nm` from the toolchain first on PATH. Set `UNIXNU_SDKROOT`, `XNU_TOOLCHAIN_BIN`, `DARWIN_TRIPLE=arm64e-apple-macos27.0`,
an empty `CROSS_EXTRA_FLAGS`, and `MACOSX_DEPLOYMENT_TARGET=27.0`. Mesa's pinned commit is also on
github.com/chaotic-cx/mesa-mirror. Pass the two outputs to `pack-stage1-esp.py` as `--gpu-addon` and `--trust-cache`.

After changing the Rust or C++ part, run their own tests on Linux in the patched checkout (`.cache/gpu-reference/NativeMetal`). Expected: one check of
`pm4_a740_test` fails, because `build-gpu-addon.py` turns the -1 to 1 depth range off (for Chess).

    cd rust/native-metal-v2-ffi && cargo +1.98.0-x86_64-unknown-linux-gnu test
    cd cpp/pm4-a740 && g++ -std=c++20 -w -I../../schema/include -Iinclude -Ithird_party/mesa-registers/generated -Isrc \
        tests/pm4_a740_test.cpp src/*.cpp -o /tmp/pm4 && /tmp/pm4

### The GPU check

QEMU has no GPU, so `tools/gpu-check/gpu-check.m` tests the bundle on the laptop. It renders a gradient, an enlarged texture
and a soft shadow, the last also by way of a transparent layer, and compares every pixel. It also fills the mip levels of a depth
and stencil texture one from another and compares those. It has Core Image draw a white picture of 1440x960 again and again, as Photo
Booth takes its photos, and counts those with rows that were copied before they were drawn. The account below runs it 30 seconds after
the login, with compressed surfaces (UBWC) off, as they are by default, and on. The results are in the boot log as `A14 GPU check:`.
With the argument `gl` the program reads depths back through OpenGL (`A14 GL check:`), as Chess does to find the square under the
pointer, and with `modes` it lists the display modes (`A14 modes:`). `A14 driver:` lines are the Metal bundle's complaints about apps.

    clang -target arm64e-apple-macos27.0 -isysroot SDK -O2 -fobjc-arc tools/gpu-check/gpu-check.m \
        -framework Foundation -framework CoreFoundation -framework CoreGraphics -framework CoreImage -framework IOSurface -framework Metal -framework OpenGL -lGL -o a14-gpu-check
    codesign --force --sign - --pagesize 4096 --identifier org.unixnu.a14-gpu-check a14-gpu-check

It runs only when its CDHash is trusted. `scripts/trust-append-module.py BASE OUT HASH HASH` in the UniXNU tree makes the trust cache
again from the three-module one, with the hash of the bundle (`build-gpu-addon.py` prints it) and the hash of this program. Pass the
program to `make-account-addon.py` as `--gpu-check`.

QEMU has its memory in one piece. The laptop has a small bank below 4 GiB and a large one far above it, and the kernel gives out the
small one in single pages only. `tests/emulator/two-banks.c` is a UEFI program that makes QEMU look like that: build it, copy it to
the test image as `EFI/BOOT/BOOTAA64.EFI`, and keep the real loader beside it as `BOOTREAL.EFI`. Use it for every test that needs low memory.

    clang --target=aarch64-unknown-windows -ffreestanding -fshort-wchar -O1 -Wno-deprecated-non-prototype -c two-banks.c -o two-banks.o
    lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /out:two-banks.efi two-banks.o

## Wi-Fi

The driver is Linux's ath11k, compiled into the kernel. The build needs a checkout of [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) at the
commit named in `scripts/build-a14-wifi.py`, with its dependencies fetched and Linux's `drivers/net/wireless/ath/ath11k` in its Linux
tree. Point `A14_WIFI_MODULE` at it before building the kernel.

The add-on contains three more parts:

- The firmware: `amss.bin`, `m3.bin`, `board-2.bin` and `regdb.bin` of `ath11k/WCN6855/hw2.0` in linux-firmware, at the commits in
  [proprietary-files.txt](../proprietary-files.txt). Do not commit them. `amss2.bin` and
  `amss3.bin` are optional other versions of `amss.bin`, which the driver tries when the first does not start. a14-usb-19 has 3.6510.41,
  .45 and .23, from the history of that folder.
- `wpa_supplicant`, which handles passwords and keys. Build it in the Ath12kWifi checkout, sign it and put its CDHash in the trust cache:

      python3 tools/build-supplicant.py --target macos
      codesign --force --sign - --pagesize 4096 --identifier org.unixnu.wifi.supplicant wpa_supplicant

- `unixnu-absentd` from the UniXNU tree's `scripts/absent-service`. The kernel does not start `wifip2pd`, `mobileactivationd` and `cryptexd`
  (`deny-exec`) and runs this program for them, which refuses each client at once. Without it `airportd` waits for `wifip2pd` without a limit and
  does not search for networks. Put its CDHash in the trust cache too:

      clang -target arm64e-apple-macos27.0 -isysroot SDK -Os -fblocks -framework CoreFoundation absentd.c -o unixnu-absentd
      codesign --force --sign - --pagesize 4096 --identifier org.unixnu.absentd unixnu-absentd

- Pass them to `make-account-addon.py`: `--wifi-firmware DIR --supplicant wpa_supplicant --stand-in unixnu-absentd`.

In QEMU, `wifi=3` starts the driver on memory that answers like the chip up to its version. Expected: the driver stops by itself
(`A14 wifi: self-test`) and the system still runs. The remaining steps need the laptop.

macOS's `airportd` asks the driver about `en0` when it starts, which is before the radio is there, and without an answer it ignores the driver until the
next start. The driver therefore announces `en0` again once the radio is there, and then says that Wi-Fi has become available, after a wake too, until
there is a link (`WifiAvailable.h`, log lines `announcing en0 to macOS` and `telling macOS that Wi-Fi is available`). Any `wifi-aj` value leaves this
out. The times have a host test: `g++ -std=c++20 -I package/a14-wifi tests/a14-wifi-available.cpp -o /tmp/a14-wifi-available && /tmp/a14-wifi-available`.

## Bluetooth

The driver is [QcaBluetooth](https://github.com/UniXNU/QcaBluetooth), which loads the chip's firmware with Linux's `btqca.c` and gives macOS's own
`bluetoothd` a serial device, `/dev/cu.BLTH`. Clone it, check out the commit named in `scripts/build-a14-bluetooth.py`, and point
`A14_BLUETOOTH_MODULE` at it before building the kernel. That script changes the chip's type to the A14's.

Four host tests run without the laptop. The last one needs the module and the firmware files. It runs the whole start of the chip against a
model of the chip, through the same UART code as the kernel. Expected: a PASS from each.

    g++ -std=c++20 -fsanitize=address,undefined -I package/a14-bluetooth tests/a14-bluetooth.cpp -o /tmp/a14-bluetooth && /tmp/a14-bluetooth
    g++ -std=c++20 -fsanitize=address,undefined -I package/a14-bluetooth tests/a14-bluetooth-trace.cpp -o /tmp/a14-bluetooth-trace && /tmp/a14-bluetooth-trace
    g++ -std=c++20 -fsanitize=address,undefined -I package/a14-bluetooth tests/a14-bluetooth-pause.cpp -o /tmp/a14-bluetooth-pause && /tmp/a14-bluetooth-pause
    python3 tests/a14-bluetooth-start.py QCABLUETOOTH FIRMWARE

While Bluetooth settings are open, macOS searches for devices without a break, also during a connection. `A14BtPause.h` stops the classic search and
the LE scan for 30 seconds when an LE link comes up, as Linux does before it connects. macOS gets the answers it expects. Outside that time an LE scan
listens at most a fifth of the time (`qbt_set_wifi_coex`).

`A14BtConnect.h` changes a few packets so that LE links are opened as Linux opens them: macOS does not see the chip's 2M radio mode and uses 1M, and
"Write LE Host Support" gets the only values that the chip takes. If links die before the first packet (reason 3e), it tries other values, two links
for each plan: 0 macOS's, 1 Linux's, 2 also the device's address in place of the accept list, 3 also a random address of its own. The log names the plan.

The boot log has a line for each step of a connection (`A14 bluetooth: link:`), up to 600 in one start: who asked for what, how it ended, and the
reason of each break. The numbers are the Bluetooth specification's. The lines never contain addresses, names, keys, passkeys or anything a device
sent as a value.

When the chip stops answering while `bluetoothd` has the device open, the driver sends the event Hardware Error before it closes the device.
`bluetoothd` then starts itself again, and its open starts the chip (`the chip is lost`, at most 20 times). A start that fails is tried once more at
once. After three failures in a row the next try comes a minute later, then after two minutes, four and so on.

The add-on contains two more parts:

- The firmware: every `hpbtfw21.tlv`, `hpnv21*`, `wcnhpbtfw21.tlv` and `wcnhpnv21*` of `qca` in linux-firmware, at the commit in
  [proprietary-files.txt](../proprietary-files.txt). Do not commit them.
- Three programs. `bluetoothd` of the same macOS (`/usr/sbin/bluetoothd` on the OS image) expects a chip by Apple. QcaBluetooth's tool changes the
  places that do, builds the library that the changed program loads, and a small replacement for `BlueTool`. The kernel shows them over
  `/usr/sbin` and `/usr/lib` (`macos-addon-sbin.patch`); the system volume stays as it is. With the tools and the variables of the Metal bundle:

      git -C QCABLUETOOTH apply "$PWD/patches/qcabluetooth/link-ready.patch" "$PWD/patches/qcabluetooth/packet-timer.patch"
      python3 QCABLUETOOTH/tools/build-userland.py OUT --bluetoothd bluetoothd --os macos27
      python3 tests/a14-bluetooth-ready.py OUT/bin/bluetoothd

  The first patch: after the features reply of a new LE device, `bluetoothd` waits for an event about longer packets or the 2M radio mode if both
  sides have them. It never asks for that change, because Apple's chips start it by themselves. Now it does not wait. The second patch: the rest of
  a packet may take ten seconds and not one before `bluetoothd` resets the chip. The program itself can be busy for longer than a second between
  the two steps in which it reads a packet, for example while it saves a pairing. The test runs the program's own handlers in Unicorn
  (`pip install unicorn`). Expected: `a14-bluetooth-ready: PASS`.

  `OUT/report.json` has the three CDHashes. All of them have to be in the trust cache.

Pass them to `make-account-addon.py`: `--bluetooth-firmware FIRMWARE --bluetooth-programs OUT`.

## Sound output

`tools/silent-output` is macOS's sound output. It hands the samples to the kernel (`A14SoundService.cpp`, `A14SoundPlayer.h`), which passes
them on to the speakers. `loud.h` amplifies them by up to 9 dB for the speakers, with a limiter, so that no peak exceeds the level that Linux
allows. Without speakers it only supplies a clock, because Safari plays no video when macOS has no sound output.
It is also macOS's microphone, which `A14SoundRecorder.h` feeds. The microphones are on only while something records, except for 1.5 seconds
after each start: that test puts how loud it was into the boot log ("A14 audio: microphones rest"), and nothing else.
While a screen at the HDMI socket takes sound, the plug-in has a second output with the screen's name (`A14HdmiSound.h`). It has no volume of
its own. The boot log then has "A14 HDMI sound" lines.
`coreaudiod` loads it from `/Library/Audio/Plug-Ins/HAL`. Its Info.plist names the kernel's class, or the helper's sandbox refuses it. Build it with the tools of the Metal bundle:

    UNIXNU_SDKROOT=SDK python3 tools/silent-output/build.py A14Output

It prints two CDHashes, one for each processor type. Both have to be in the trust cache. Pass the file to `make-account-addon.py` as
`--sound-output A14Output`. The boot log then has "A14 account: sound" lines with the outputs macOS found.

## The camera extension

`package/a14-camera/extension` is the camera that apps see. It needs the SDK and the toolchain of the Metal bundle, `rcodesign` and
`ld64.lld-18`:

    UNIXNU_SDKROOT=SDK XNU_TOOLCHAIN_BIN=/opt/unixnu-linux/CommandLineTools/usr/bin scripts/build-a14-camera-extension.py OUT

It prints one CDHash, which has to be in the trust cache: the entitlement that lets it be a camera extension and open the kernel's
`A14CameraService` counts only for programs that the system knows. Pass the directory to `make-account-addon.py` as
`--camera-extension OUT`. The boot log has "A14 camera: opened by pid=N result=0" when an app first asks for the camera.

## The account

Setup Assistant does not finish on this board, because there is no Secure Enclave. `tools/make-account-addon.py` adds an account with
automatic login to the GPU addon. Pass its output to `pack-stage1-esp.py` as `--gpu-addon` instead. It needs copies of two
folders below `/System/Library/Templates/Data` on the system volume (libfsapfs reads them from the decrypted image):

- `--groups DIR`: `private/var/db/dslocal/nodes/Default/groups`, for its `admin.plist` and `staff.plist`.
- `--user-template DIR`: `Library/User Template`, for its `Non_localized` and `English.lproj`. loginwindow makes the account's home
  folder from this template, so the addon puts its settings there.

loginwindow logs in by itself only the first time it starts. The kernel therefore writes the addon's files before launchd starts,
and `kcpassword` is one of them. It leaves the account's files alone once `/private/var/db/.a14-account` is there
(`a14-keep-account.patch`), so changes made in macOS stay. The password can be read from the addon, so use one that is not used elsewhere.

## Next steps

- [Write the USB drive and start it](first-boot.md)
- [Record the results](https://unixnu.com/porting/records)
