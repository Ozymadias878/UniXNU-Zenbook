# Device agent guide

This repository owns the board DTS, the drivers and patches of the Zenbook A14 UX3407QA, its component selection, its firmware inputs
and its packaging.

## Read first

Read [README.md](README.md) and the affected areas of [porting.toml](porting.toml), then:

| Task | Required reading |
| --- | --- |
| Every change | [Porting](https://unixnu.com/porting/), [device repository](https://unixnu.com/porting/device-repository), [porting records](https://unixnu.com/porting/records) |
| Hardware | [Device tree](https://unixnu.com/porting/device-tree), [driver adaptation](https://unixnu.com/porting/drivers), Linux `hamoa.dtsi`, `purwa.dtsi` and `x1-asus-zenbook-a14.dtsi` |
| Kernel | [Source and patches](https://unixnu.com/xnu/source-and-patches), [patch reference](https://unixnu.com/xnu/patch-reference), `patches/xnu/series` |
| GPU and display | [GPU](https://unixnu.com/porting/gpu), [LLM-Docs](https://github.com/UniXNU/LLM-Docs) |
| Images | [Prelink](https://unixnu.com/concepts/prelink), [docs/linux-build.md](docs/linux-build.md) |
| Tests on the laptop | [Bring-up](https://unixnu.com/porting/bring-up), [docs/first-boot.md](docs/first-boot.md) |
| Documentation | [Writing rules](https://unixnu.com/contributing/documentation#writing-rules) |

## Change procedure

1. Search the [component catalog](https://unixnu.com/reference/components) and the UniXNU device repositories before adding code.
2. Change the implementation and the affected areas of `porting.toml` in the same commit.
3. Run the host tests of the changed files. Each file in `tests/` starts with, or [docs/linux-build.md](docs/linux-build.md) gives, its
   compile command.
4. Build the image and run the QEMU tests of [docs/linux-build.md](docs/linux-build.md#start-the-image-in-qemu).
5. Run the record checker from the UniXNU checkout:

   ```sh
   python3 scripts/porting-record.py check --device ../UniXNU-zenbook-a14
   ```

6. After a run on the laptop, add a row to `docs/results.md`, a log excerpt to `docs/logs/` and the evidence to `porting.toml`.

## Rules

- Report host, QEMU, CI and laptop results separately. A result of another device is not a result of this board. Write "Not run on
  the laptop" until a log of an A14 exists.
- Never write to the internal NVMe, its partitions or the Windows boot entries. `package/a14-nvme` only reads it. Do not add a command to
  `nvmeMayGo()` without the owner's approval. Erasing a USB drive needs the owner's approval.
- Keep the signature, volume identity and integrity checks.
- Do not commit Apple files, firmware, signing keys, built images, full logs or device identifiers.
- Never log key reports.
- Keep the inherited `yoga-*` names. Kernel patches and build scripts refer to them.
