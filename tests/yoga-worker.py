#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Exercise the real worker, mapping lifetime and log writer with mock IOKit and USB."""
import os
from pathlib import Path
import runpy
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
usb = root / "package/yoga-usb"
read_log = runpy.run_path(str(root / "tools/read-yoga-boot-log.py"))["read_log"]
with tempfile.TemporaryDirectory() as temp:
    work = Path(temp)
    for name in ("IOKit/IOReturn.h", "IOKit/IODeviceMemory.h", "IOKit/IOLib.h",
                 "IOKit/IOBufferMemoryDescriptor.h", "IOKit/IOService.h",
                 "IOKit/IODeviceTreeSupport.h", "kern/thread.h", "kern/task.h",
                 "pexpert/pexpert.h", "libkern/crc.h", "libkern/c++/OSData.h", "libkern/c++/OSIterator.h",
                 "libkern/c++/OSDictionary.h"):
        (work / name).parent.mkdir(parents=True, exist_ok=True)
        (work / name).touch()
    source = (usb / "YogaUsbTransport.cpp").read_text()
    start = source.index("    uint64_t ticks;", source.index("uint64_t xhci_now_us(void)"))
    source = source[:start] + "    return clockUs;\n" + source[source.index("\n}", start):]
    start = source.index('extern "C" void yoga_clock_sample(void)')
    (work / "transport.cpp").write_text(source[:start] + source[source.index("A14_USB_SMALL void yogaSampleReport()", start):])
    source = (usb / "YogaBootLog.cpp").read_text()
    start = source.index("// Shut Down and Restart end here")     # firmware calls
    (work / "bootlog.cpp").write_text(source[:start] + source[source.index('extern "C" void yoga_critical_stage', start):])
    test = work / "test"
    log = work / "snapshot.bin"
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Werror",
                    "-I", str(work), "-I", str(usb), str(root / "tests/yoga-worker.cpp"),
                    "-o", str(test)], check=True)
    output = subprocess.check_output([str(test), str(log)], timeout=15)
    assert b"Yoga sampler: report=46 complete" in output
    data = bytearray(log.read_bytes())
    seq, panic, text = read_log(data)
    assert panic == 1 and b"Yoga first panic: host sample" in text and b"backtrace of the host sample" in text
    # The snapshot before it is whole too. Each is one of two slots.
    newest = max((int.from_bytes(data[at * 4096 + 8:at * 4096 + 16], "little"), at) for at in (1, 514))
    assert newest[0] == seq
    data[(newest[1] + 1) * 4096] ^= 1
    before, panic, text = read_log(data)
    assert before == seq - 1 and b"Yoga first panic: host sample" in text
    for tick, stage in [(90,0), (94,1), (112,2), (240,3)]:
        row = next(x for x in text.splitlines() if f"Yoga writer: tick={tick} ".encode() in x)
        assert f"critical_pid={173 if stage else 0} critical_stage={stage}".encode() in row
    print("PASS: independent writer during stalled report 46, 61 samples, small saves, panic takeover and CRC recovery")
