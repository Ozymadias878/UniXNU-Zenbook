// Host test of A14LogNoise.h: which lines the saved log leaves out. The lines are from a14-usb-54's log.
#include "A14LogNoise.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static bool noise(const char *text) { return a14::logNoise(text, int(strlen(text))); }

int main()
{
    assert(noise("exit: pid 345 bash status 0\n"));
    assert(!noise("exit: pid 192 apfs.util status 0xfffffd00\n"));
    assert(!noise("exit: pid 345 bash status 0 reason 2:11 flags 0\n"));
    assert(!noise("exec: pid 345 bash\n"));
    assert(noise("NMV2ERR pid=173 seq=4: target own mtlFmt=80 fmt=80 layout=0 usage=0x5 store=2\n"));
    assert(noise("NMV2ERR pid=173 seq=1: iosurface_xr10_compat mtlFmt=550 fourcc=0x62336138\n"));
    assert(!noise("NMV2ERR pid=173 seq=17: newBufferNoCopy -> nil (null_or_zero ptr=0x0 len=0)\n"));
    assert(noise("_process_matches_constraint: error: Requirement not satisfied: Constraint not matched\n"));
    assert(noise("apfs_is_valid_class:2477: disk9s1 rejecting class open (class 1) because we're not content protected\n"));
    assert(noise("xpcproxy[1077] triggered unnest of range 0x1f8800000->0x1ffa00000 of DYLD shared region\n"));
    // Never a part of a line, several lines at once, or a line of ours.
    assert(!noise("exit: pid 345 bash status 0"));
    assert(!noise("exit: pid 345 bash status 0\nA14 video: test ended\n"));
    assert(!noise("A14 video: test ended, mark cleared=0\n"));
    assert(!noise("\n") && !noise("") && !a14::logNoise(nullptr, 9));
    // It reads nothing behind the given size.
    char edge[32]; memset(edge, 'x', sizeof edge); memcpy(edge, "exit: pid 1 a status 0\n", 23);
    assert(a14::logNoise(edge, 23) && !a14::logNoise(edge, 22) && !a14::logNoise(edge, 9));
    puts("a14-log-noise PASS");
}
