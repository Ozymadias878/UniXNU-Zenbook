// SPDX-License-Identifier: MIT
// The role of the volume that macOS sees at "/".
//
// The SystemOS volume lies over the root volume (native_owner_cache_prepare in kern_exec.c), and macOS is told that "/" is the
// SystemOS volume (native_union_identity in vfs_subr.c). The root volume has the role "System", the SystemOS volume has none.
// Programs that look for the role of "/" in the registry then find an unknown read-only disk: Installer refuses every package for
// the whole system. So the volume that stands in for the root volume gets its role as well. Only in the registry; no disk is written.
#include <IOKit/IOBSD.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOMedia.h>
#include <sys/types.h>

namespace {
constexpr const char *kRoleKeys[] = {"Role", "RoleValue"};

IOService *copyVolume(dev_t device) {
    OSDictionary *match = IOService::serviceMatching("IOMedia");
    OSIterator *all = match ? IOService::getMatchingServices(match) : nullptr;
    if (match) match->release();
    IOService *found = nullptr;
    while (OSObject *next = all ? all->getNextObject() : nullptr) {
        IOService *media = OSDynamicCast(IOService, next);
        OSNumber *major = media ? OSDynamicCast(OSNumber, media->getProperty(kIOBSDMajorKey)) : nullptr;
        OSNumber *minor = media ? OSDynamicCast(OSNumber, media->getProperty(kIOBSDMinorKey)) : nullptr;
        if (!major || !minor || makedev(major->unsigned32BitValue(), minor->unsigned32BitValue()) != (int)device) continue;
        media->retain();
        found = media;
        break;
    }
    if (all) all->release();
    return found;
}
} // namespace

// Gives the volume `over` the role of the volume `under`. Returns how many of the role's keys it got.
extern "C" int a14_system_volume_role(dev_t under, dev_t over) {
    IOService *from = copyVolume(under), *to = copyVolume(over);
    int copied = 0;
    if (from && to && from != to) {
        for (const char *key : kRoleKeys) {
            OSObject *value = from->copyProperty(key);
            if (value && to->setProperty(key, value)) copied++;
            if (value) value->release();
        }
    }
    IOLog("A14 system volume: found under=%d over=%d, role keys copied=%d\n", from != nullptr, to != nullptr, copied);
    if (from) from->release();
    if (to) to->release();
    return copied;
}
