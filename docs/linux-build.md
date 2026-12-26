# Building without Xcode, on Linux

UniXNU can run its kernel step on Linux, but upstream only does so for a plain arm64 kernel. This board needs arm64e.
A Mac is still needed once, for two small pieces that only Apple's disk tools can make. It can run any macOS that has
`/usr/bin/aea`, `hdiutil` and Python 3.9 or later. Both parts have run: the Mac part on macOS 13.0.

Work from a UniXNU checkout at `6f346bb4616a5e04e97f7d8fbc5d6a301fb2e7f4`, on x86-64 Ubuntu.

1. Apply `patches/linux-host/unixnu-linux-arm64e.patch` to the checkout.
2. Build the toolchain with `sudo scripts/linux/setup-toolchain.py`, after adding
   `patches/linux-host/llvm-ptrauth-options.patch` to its LLVM source. Apple's kernel headers use a fourth `__ptrauth`
   argument, `"authenticates-null-values"`. Upstream clang cannot parse it, and its code generation ignores it for
   stores and loads. Do not strip the argument from the headers instead: Apple's kernel extensions sign null in those
   fields, so a kernel that does not would disagree with them at run time.
3. Also install `llvm-objcopy` from the same LLVM build. Ubuntu's version 18 lacks Mach-O `--globalize-symbol`. Provide a
   `brew` command that answers `brew --prefix llvm` with the toolchain's folder.
4. Unset `GITHUB_TOKEN` and `GH_TOKEN` if they are set and cannot read public repositories.
5. Make the Mac kit with `tools/pack-mac-seeds.py a14-mac-seeds.zip`, run it on a Mac, and bring back `a14-seeds.tar.gz`.
6. Run `tools/prepare-usb-root-linux.py TREE WORK` for the trust caches and signed root policies. It downloads and
   decrypts the system images, which takes about 30 GB. The signing keys stay in the build tree, and the kernel carries
   their public half, so regenerate the policies and the kernel together.
7. Generate `YogaIscSeed.h` from the Mac's `yoga-isc` with `tools/pack-yoga-isc.py`. The kernel compiles it in.
8. Set `YOGA_MACOS_SDK` to an unpacked macOS SDK (see "The Metal bundle" below for the download). The keyboard and touchpad
   driver needs its `Kernel.framework` HIDDriverKit headers.
9. Build with `./unixnu build kernel`, then pack with `tools/pack-stage1-esp.py`, as `.github/workflows/stage1-kernel.yml`
   does. Pass `--usb-root-exe` as well.

`usb-root.exe` cross-compiles with any C compiler for Windows on Arm, for example the `ziglang` package from PyPI:

    CGO_ENABLED=1 GOOS=windows GOARCH=arm64 CC="zig cc -target aarch64-windows-gnu" \
      go build -trimpath -ldflags '-s -w' -o usb-root.exe .

The `codesign` audit of six system binaries is skipped on Linux. The images and trust caches are still checked against
the same pinned digests.

## Boot the bundle in QEMU before copying it to a USB drive

The A14 gives very little to debug from, so run each new bundle in an emulator first. This found two faults that builds
and hash checks do not show: a wrong CPU subtype on the kernel's entry in the prelinked file, which the loader refuses with
"Load Error", and C++ member function pointers that `iig` output called with the wrong signature. Both fixes are in
`unixnu-linux-arm64e.patch`, so rebuild `iig` with the patched `scripts/linux/iig-port-darwin-target.patch`.

Put `esp/EFI` on a FAT32 image and start it with Ubuntu's `qemu-system-arm` and `qemu-efi-aarch64`:

    qemu-system-aarch64 -M virt,gic-version=3 -cpu neoverse-n2,pauth-impdef=on -m 11G \
      -drive if=pflash,format=raw,readonly=on,file=/usr/share/AAVMF/AAVMF_CODE.no-secboot.fd \
      -drive if=pflash,format=raw,file=vars.fd -device ramfb -device qemu-xhci \
      -drive if=none,id=u,format=raw,file=esp.img -device usb-storage,drive=u \
      -nic none -display none -monitor unix:mon,server,nowait -no-reboot

- `-cpu max` is no use: it has 52-bit addresses, and XNU stops on an assertion about them.
- With the shipped device tree the kernel stops at "CPU configuration in device tree is invalid". The A14's interrupt
  controller is missing, so UniXNU's CPU driver gives up and Apple's takes over. For a test copy only, set `/arm-io`
  `ranges` to `0, 0x08000000, 0x1000000`, `/arm-io/intc` `reg` to `0, 0x10000, 0xA0000, 0x100000` and its
  `redistributor-stride` to `0x20000`, and rename `cpu1` to `cpu7` and their `device_type`.
- A good bundle then reaches stage 10 and stops with "Yoga USB root extent missing", because the root image and the A14's
  USB controller are not there. QEMU cannot test the GPU, the root volume, or more than one core.
- **Display test:** in the test copy's `unixnu.toml`, change `native-source-storage=1` to `0` and add `a14-swap-test=1`.
  The kernel then starts the display driver and waits for a root disk. `package/yoga-usb/YogaSwapTest.h` opens the same
  user client as WindowServer and submits eleven IOSurfaces: five of other sizes, as a scaled display mode gives, and six of the panel's size, most in WindowServer's `b3a8` format. After
  each it compares every pixel of the panel's memory with the picture. A pass says `wrong pixels=0` six times and
  `Yoga swap test: pictures PASS`. The screen has no kernel text (that takes `vc-text=1`), so read the messages from memory (symbol
  `_msgbufp`), not from the screen. Then compare the screen itself: `screendump SCREEN.ppm` in the QEMU monitor, and
  `python3 tests/yoga-picture.py SCREEN.ppm`. Do not judge the picture by eye: a build with every colour wrong once passed that way.
- **Memory test:** the display test then takes 3 GiB of the RAM disk's pages and gives them back. A pass shows
  `Yoga store test: ... PASS` (the store of the Data disk, with a drive in memory) and `Yoga pool test: pages=786432 bad=0`, and `zones=` does not grow in the `Yoga memory:` lines around it. Start QEMU with
  `-m 18G` for this, so that it has the A14's high memory bank.
- **Input test:** in the same copy, change `a14-input=1` to `a14-input=2`. The kernel publishes a test keyboard and mouse and
  sends each a report. A pass shows `key=0/0 move=0`, then a chain of A14InputDevice, IOHIDInterface and IOHIDEventDriver for
  each, with a `LastReportTime`. Then a test touchpad becomes a trackpad with an AppleMultitouchDevice at the end of its chain,
  a mouse while nobody asks for its frames, a trackpad again, and a mouse for good. The test reads the pointer events of the
  touchpad's mouse as hidd does: `A14 input test: clicks PASS` means that each click and drag came out of Apple's event driver, both
  as a trackpad and as a mouse. The I2C part has its own host test:
  `g++ -std=c++20 -I package/yoga-usb tests/a14-input.cpp -o /tmp/a14-input && /tmp/a14-input`. The same goes for `a14-usb-tune` (the USB speed settings), `a14-scale` (the
  scaling of pictures), `yoga-data-telemetry` and `yoga-data-store` (saving through power cuts and drive errors) and
  `a14-boot-reads` (reading ahead at the start; for these two add `-pthread -O1 -fsanitize=address,undefined`).
- IOKit power management is on (see `patches/xnu/a14-active-event-sources.patch`). `active-event-sources=0` turns it off,
  and with it sleep.
- **Sleep test:** in the same copy, add `a14-sleep-test=5 cpus=1`. The kernel goes to sleep by itself a minute after `A14 sleep: ready` and
  wakes 5 seconds later. A pass shows `A14 sleep: on`, `asked to sleep`, `saved`, then `awake by A14 timer after 5000 ms` (about) with
  `unarmed=0 core failures=0`, and the test's core works again afterwards: run the display test after it. The emulator has no lid and no
  keyboard. Their part has a host test: `g++ -std=c++20 tests/a14-sleep.cpp -o /tmp/a14-sleep && /tmp/a14-sleep`.

- **Ports test:** in the same copy, add `a14-ports=2` and give QEMU a second controller: `-machine highmem-ecam=off -device qemu-xhci,id=x2
  -device usb-kbd,bus=x2.0,port=1 -device usb-mouse,bus=x2.0,port=2 -drive if=none,id=s,format=raw,file=stick.img
  -device usb-storage,bus=x2.0,port=3,drive=s`. A pass lists an `IOHIDEventDriver` for each input device and an `IOMedia` for the stick
  under `A14 ports: emulator devices=3`. The start-up of the A14's own controllers has a host test:
  `g++ -std=c++20 -I package/a14-ports tests/a14-ports.cpp -o /tmp/a14-ports && /tmp/a14-ports`.

## The Metal bundle (GPU addon)

`tools/build-gpu-addon.py` builds the userspace GPU driver and the four-module trust cache. It is written for a Mac;
these pieces in `tools/gpu-addon-linux/` stand in for Xcode:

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

After changing the Rust or C++ part, run their own tests on Linux in the patched checkout (`.cache/gpu-reference/NativeMetal`). One check of
`pm4_a740_test` fails on purpose, because `build-gpu-addon.py` turns the -1 to 1 depth range off (for Chess).

    cd rust/native-metal-v2-ffi && cargo +1.98.0-x86_64-unknown-linux-gnu test
    cd cpp/pm4-a740 && g++ -std=c++20 -w -I../../schema/include -Iinclude -Ithird_party/mesa-registers/generated -Isrc \
        tests/pm4_a740_test.cpp src/*.cpp -o /tmp/pm4 && /tmp/pm4

### The GPU check

The emulator has no GPU, so `tools/gpu-check/gpu-check.m` tests the bundle on the laptop: it renders a gradient, an enlarged texture
and a soft shadow, the last also by way of a transparent layer, and compares every pixel. It also fills the mip levels of a depth
and stencil texture one from another and compares those. The account below runs it 30 seconds after
the login, with compressed surfaces (UBWC) off, as they are by default, and on. The results are in the boot log as `A14 GPU check:`.
With the argument `gl` the program reads depths back through OpenGL (`A14 GL check:`), as Chess does to find the square under the
pointer, and with `modes` it lists the display modes (`A14 modes:`). `A14 driver:` lines are the Metal bundle's complaints about apps.

    clang -target arm64e-apple-macos27.0 -isysroot SDK -O2 -fobjc-arc tools/gpu-check/gpu-check.m \
        -framework Foundation -framework CoreFoundation -framework CoreGraphics -framework CoreImage -framework IOSurface -framework Metal -framework OpenGL -lGL -o a14-gpu-check
    codesign --force --sign - --pagesize 4096 --identifier org.unixnu.a14-gpu-check a14-gpu-check

It runs only when its CDHash is trusted. `scripts/trust-append-module.py BASE OUT HASH HASH` in the UniXNU tree makes the trust cache
again from the three-module one, with the hash of the bundle (`build-gpu-addon.py` prints it) and the hash of this program. Pass the
program to `make-account-addon.py` as `--gpu-check`.

The emulator has its memory in one piece. The laptop has a small bank below 4 GiB and a large one far above it, and the kernel gives out the
small one in single pages only. `tests/emulator/two-banks.c` is a UEFI program that makes the emulator look like that: build it, copy it to
the test image as `EFI/BOOT/BOOTAA64.EFI`, and keep the real loader beside it as `BOOTREAL.EFI`. Test anything that needs low memory with it.

    clang --target=aarch64-unknown-windows -ffreestanding -fshort-wchar -O1 -Wno-deprecated-non-prototype -c two-banks.c -o two-banks.o
    lld-link /subsystem:efi_application /entry:efi_main /nodefaultlib /out:two-banks.efi two-banks.o

## Wi-Fi

The driver is Linux's ath11k, compiled into the kernel. It needs a checkout of [Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) at the
commit named in `scripts/build-a14-wifi.py`, with its dependencies fetched and Linux's `drivers/net/wireless/ath/ath11k` in its Linux
tree. Point `A14_WIFI_MODULE` at it before building the kernel.

Three more things go into the add-on:

- The firmware: `amss.bin`, `m3.bin`, `board-2.bin` and `regdb.bin` of `ath11k/WCN6855/hw2.0` in linux-firmware. Do not commit them. `amss2.bin` and
  `amss3.bin` are optional other versions of `amss.bin`, which the driver tries when the first does not start. a14-usb-19 has 3.6510.41,
  .45 and .23, from the history of that folder.
- `wpa_supplicant`, which handles passwords and keys. Build it in the Ath12kWifi checkout, sign it and put its CDHash in the trust cache:

      python3 tools/build-supplicant.py --target macos
      codesign --force --sign - --pagesize 4096 --identifier org.unixnu.wifi.supplicant wpa_supplicant

- `unixnu-absentd` from the UniXNU tree's `scripts/absent-service`. The kernel does not start `wifip2pd`, `mobileactivationd` and `cryptexd`
  (`deny-exec`) and runs this program for them, which refuses each client at once. Without it `airportd` waits for `wifip2pd` for good and
  never searches for networks. Put its CDHash in the trust cache too:

      clang -target arm64e-apple-macos27.0 -isysroot SDK -Os -fblocks -framework CoreFoundation absentd.c -o unixnu-absentd
      codesign --force --sign - --pagesize 4096 --identifier org.unixnu.absentd unixnu-absentd

- Pass them to `make-account-addon.py`: `--wifi-firmware DIR --supplicant wpa_supplicant --stand-in unixnu-absentd`.

In the emulator, `wifi=3` starts the driver on plain memory that answers like the chip as far as its version. It has to give up on its own
(`A14 wifi: self-test`) with the system still running. Everything after that needs the laptop.

## Sound output

`tools/silent-output` is macOS's sound output. It hands the samples to the kernel (`A14SoundService.cpp`, `A14SoundPlayer.h`), which passes
them on to the speakers. `loud.h` amplifies them by up to 9 dB for the speakers, with a limiter, so that no peak gets louder than Linux
allows. Without speakers it only keeps time: videos do not play in Safari when macOS has no sound output at all.
It is also macOS's microphone, which `A14SoundRecorder.h` feeds. The microphones are on only while something records, except for 1.5 seconds
after each start: that test puts how loud it was into the boot log ("A14 audio: microphones rest"), and nothing else.
`coreaudiod` loads it from `/Library/Audio/Plug-Ins/HAL`. Its Info.plist names the kernel's class, or the helper's sandbox refuses it. Build it with the tools of the Metal bundle:

    UNIXNU_SDKROOT=SDK python3 tools/silent-output/build.py A14Output

It prints two CDHashes, one for each processor type. Both have to be in the trust cache. Pass the file to `make-account-addon.py` as
`--sound-output A14Output`. The boot log then has "A14 account: sound" lines with the outputs macOS found.

## An account

Setup Assistant does not finish here. `tools/make-account-addon.py` adds an account with
automatic login to the GPU addon. Pass its output to `pack-stage1-esp.py` as `--gpu-addon` instead. It needs copies of two
folders below `/System/Library/Templates/Data` on the system volume (libfsapfs reads them from the decrypted image):

- `--groups DIR`: `private/var/db/dslocal/nodes/Default/groups`, for its `admin.plist` and `staff.plist`.
- `--user-template DIR`: `Library/User Template`, for its `Non_localized` and `English.lproj`. loginwindow makes the account's home
  folder from this template, so the addon puts its settings there.

loginwindow logs in by itself only the first time it starts. The kernel therefore writes the addon's files before launchd starts,
and `kcpassword` is one of them. It leaves the account's files alone once `/private/var/db/.a14-account` is there
(`a14-keep-account.patch`), so changes made in macOS stay. The addon can give the password away, so choose one that guards nothing else.
