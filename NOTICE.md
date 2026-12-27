# Credits and licenses

## Which license covers what

- A file with an SPDX line or a license header is under that license.
- `patches/` changes other projects' code. Each patch is under the license of the code it changes: Apple's APSL 2.0 for
  `patches/xnu/`, Apache 2.0 with LLVM exceptions for `patches/linux-host/llvm-ptrauth-options.patch`, BSD-2-Clause-Patent for
  the UniXNU patches.
- Other files written for this port are under [LICENSE](LICENSE) (BSD-2-Clause-Patent, the license of UniXNU).
- Files taken over from ccmd16/UniXNU-yoga-slim7x without a license header stay their authors' copyright. That repository had no
  license file at the commit used here, and [LICENSE](LICENSE) does not cover them.

[LICENSES/](LICENSES) holds the texts for BSD-2-Clause-Patent, MIT and GPL-2.0. Other texts are next to the code they cover.

A built kernel combines GPL-2.0 code (the Wi-Fi and Bluetooth modules, `package/a14-bluetooth`, `package/a14-ports`, `package/a14-hdmi`, `package/a14-nvme`) with Apple's kernel extensions. Build it for
yourself. Do not distribute it.

## Where the code comes from

| Project | What is used here | License |
| --- | --- | --- |
| [ccmd16/UniXNU-yoga-slim7x](https://github.com/ccmd16/UniXNU-yoga-slim7x), commit `2ad5ffd` | The starting point of this port: the `yoga-*` files, build and deploy tools | Per file, no repository license |
| [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU) | The framework this builds with; `A14UsbPower.h`, `A14Ports.cpp` adapt its QcomDwc3 | BSD-2-Clause-Patent |
| [UniXNU/UniXNU-sheng](https://github.com/UniXNU/UniXNU-sheng) | HDMI link and external display, Wi-Fi interface, Bluetooth start, input, backlight, audio processor, GLINK, sleep, AES, `usb-xhci-26C5035r.json` | BSD-2-Clause-Patent |
| [breezeczz/UniXNU-caihong](https://github.com/breezeczz/UniXNU-caihong) | USB port power in `A14Ports.cpp` | BSD-2-Clause-Patent |
| [UniXNU/Ath12kWifi](https://github.com/UniXNU/Ath12kWifi) | The Wi-Fi module's frame, fetched at build time | No license file at the time of writing |
| [UniXNU/QcaBluetooth](https://github.com/UniXNU/QcaBluetooth) | The Bluetooth module with Linux's `btqca.c`, and the changes to macOS's `bluetoothd`, fetched at build time | GPL-2.0, BSD-2-Clause-Patent |
| [UniXNU/NativeMetal](https://github.com/UniXNU/NativeMetal) | The Metal driver, fetched at build time and patched | BSD-2-Clause-Patent |
| [UniXNU/DarwinBoot](https://github.com/UniXNU/DarwinBoot) | The loader, fetched at build time | BSD-2-Clause-Patent |
| [IssacL04/UniXNU-sm8750-common](https://github.com/IssacL04/UniXNU-sm8750-common) | `patches/xnu/purwa-oryon-smp.patch` | BSD-2-Clause-Patent |
| [qusno1/UniXNU-vermeer](https://github.com/qusno1/UniXNU-vermeer) | `patches/xnu/macos-4k-stack-alignment.patch` | No license file at the time of writing |
| Snapintosh-X1E (q1n1), with code from [m1n1](https://github.com/AsahiLinux/m1n1) by the Asahi Linux contributors and Texas Instruments' dwc3 | `package/yoga-cdc`, `usb_msc.*`, `xhci.*` | MIT, BSD-3-Clause |
| [Linux](https://kernel.org) | ath11k, mac80211 and cfg80211 at build time; register facts from its device trees and drivers | GPL-2.0, ath11k BSD-3-Clause-Clear |
| [CrossDarwin/macOS-ForSheng](https://github.com/CrossDarwin/macOS-ForSheng) | One script, downloaded at build time | GPL-3.0 |
| [blacktop/ipsw](https://github.com/blacktop/ipsw), [lzfse-cgo](https://github.com/blacktop/lzfse-cgo) | `tools/usb-root/aea` | MIT, see `tools/usb-root/NOTICE.txt` |
| Android Open Source Project | `tools/uefi-font` | BSD-2-Clause, in the file |

Inherited `yoga-*` names (boot arguments, the `/chosen/yoga-gpu` node, file names) are kept on purpose, because
the kernel patches and build scripts refer to them.

Hardware facts come from the mainline Linux device trees `hamoa.dtsi`, `purwa.dtsi` and
`x1-asus-zenbook-a14.dtsi` (BSD-3-Clause), and from a read-only survey of a UX3407QA.
