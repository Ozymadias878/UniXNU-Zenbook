#!/usr/bin/env python3
"""Runs the kernel's one-time emptying of damaged indexes (patches/xnu/a14-new-link-index.patch) on a folder tree of this computer.

The functions come out of the patch as they are. The file system calls of the kernel are replaced by POSIX ones below."""
import subprocess
import sys
import tempfile
from pathlib import Path

PATCH = Path(__file__).resolve().parent.parent / 'patches/xnu/a14-new-link-index.patch'
SHIM = r'''
#include <cassert>
#include <cerrno>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
static std::string root;
static int opened, allocated;
struct file { int fd; DIR *dir; };
typedef file *vnode_t; typedef int vfs_context_t; typedef struct { char *at; size_t left; long offset; } *uio_t;
struct kdirent { uint64_t d_ino, d_seekoff; uint16_t d_reclen, d_namlen; uint8_t d_type; char d_name[1024]; };
#define dirent kdirent
#define NULLVP nullptr
#define FREAD O_RDONLY
#define FWRITE O_WRONLY
#define VNODE_LOOKUP_NOFOLLOW 0
#define Z_WAITOK 0
#define Z_ZERO 0
#define UIO_SYSSPACE 0
#define UIO_READ 0
#define MNT_WAIT 0
#define CAST_USER_ADDR_T(x) ((char *)(x))
#define kalloc_data(n, f) (allocated++, (decltype(nullptr))nullptr, Memory{calloc(1, n)})
#define kfree_data(p, n) (allocated--, free(p))
struct Memory { void *p; template <class T> operator T *() const { return (T *)p; } };
static int vfs_context_kernel() { return 0; }
static int vnode_open(const char *p, int f, int, int, vnode_t *v, vfs_context_t) {
    int fd = open((root + p).c_str(), f); if (fd < 0) return errno;
    *v = new file{fd, (f & O_DIRECTORY) ? fdopendir(fd) : nullptr}; opened++; return 0; }
static int vnode_close(vnode_t v, int, vfs_context_t) { v->dir ? closedir(v->dir) : close(v->fd); delete v; opened--; return 0; }
static int vnode_lookup(const char *p, int, vnode_t *, vfs_context_t) { return access((root + p).c_str(), F_OK) ? errno : 0; }
static void vnode_put(vnode_t) {}
static int vnode_isreg(vnode_t v) { struct stat s; fstat(v->fd, &s); return S_ISREG(s.st_mode); }
static int vnode_size(vnode_t v, off_t *n, vfs_context_t) { struct stat s; fstat(v->fd, &s); *n = s.st_size; return 0; }
struct vnode_attr { off_t size; };
#define VATTR_INIT(a) ((a)->size = -1)
#define VATTR_SET(a, field, n) ((a)->size = (n))
static int vnode_setattr(vnode_t v, vnode_attr *a, vfs_context_t) { return ftruncate(v->fd, a->size) ? errno : 0; }
static int VNOP_FSYNC(vnode_t v, int, vfs_context_t) { return fsync(v->fd) ? errno : 0; }
static uio_t uio_create(int, long, int, int) { return (uio_t)calloc(1, sizeof(*(uio_t)0)); }
static long uio_offset(uio_t u) { return u->offset; }
static void uio_reset(uio_t u, long o, int, int) { u->offset = o; }
static void uio_addiov(uio_t u, char *p, size_t n) { u->at = p; u->left = n; }
static size_t uio_resid(uio_t u) { return u->left; }
static void uio_free(uio_t u) { free(u); }
#undef dirent
static int VNOP_READDIR(vnode_t v, uio_t u, int, int *eof, int *, vfs_context_t) {
    for (;;) {
        long at = telldir(v->dir); struct dirent *e = readdir(v->dir);
        if (!e) { *eof = 1; return 0; }
        size_t n = strlen(e->d_name), r = (offsetof(kdirent, d_name) + n + 1 + 7) & ~size_t(7);
        if (r > u->left) { seekdir(v->dir, at); return 0; }
        kdirent k{}; k.d_ino = e->d_ino; k.d_reclen = r; k.d_namlen = n; k.d_type = e->d_type; memcpy(k.d_name, e->d_name, n + 1);
        memcpy(u->at, &k, r); u->at += r; u->left -= r;
    } }
static int native_gpu_addon_write(const char *p, const uint8_t *d, size_t n, int mode, vfs_context_t) {
    int fd = open((root + p).c_str(), O_CREAT | O_EXCL | O_WRONLY, mode); if (fd < 0) return errno;
    int bad = write(fd, d, n) != (ssize_t)n; close(fd); return bad ? EIO : 0; }
#define dirent kdirent
'''
MAIN = '''
int main(int, char **argv) { root = argv[1]; a14_new_indexes(); assert(!opened && !allocated); }
'''


def main() -> None:
    added = [line[1:] for line in PATCH.read_text().splitlines() if line.startswith('+') and not line.startswith('+++')]
    code = '\n'.join(added[added.index('#define A14_FOLDERS 256'):])
    code = code[:code.index('\n#endif')]
    with tempfile.TemporaryDirectory() as folder:
        base = Path(folder)
        (base / 'test.cpp').write_text(SHIM + code + MAIN)
        subprocess.run(['g++', '-std=c++20', '-w', '-fpermissive', '-fsanitize=address,undefined', base / 'test.cpp', '-o', base / 'test'], check=True)
        disk = base / 'disk'
        (disk / 'private/var/db').mkdir(parents=True)
        files = {}
        for user in ('one', 'two'):
            for box in range(60):  # More than one buffer of names.
                data = disk / f'Users/{user}/Library/Daemon Containers/{box:08X}-3B5D-4190-BBA0-AC169E494AF1/Data'
                for name, size in {'index/appintents.sqlite3': 9000, 'index/appintents.sqlite3-wal': 5000, 'index/other': 7,
                                   'Library/HybridSearch/index/C/index.db': 819200,
                                   'Library/HybridSearch/index/C/index.db.wal': {5: 1288, 6: 2049, 7: 2048}.get(box, 0)}.items():
                    if box not in (5, 6, 7) and box % 9:
                        data.mkdir(parents=True, exist_ok=True)
                        continue
                    (data / name).parent.mkdir(parents=True, exist_ok=True)
                    (data / name).write_bytes(b'x' * size)
                    keep = name in ('index/other', 'Library/HybridSearch/index/C/index.db') or (name.endswith('.db.wal') and size > 2048)
                    files[data / name] = size if keep else 0
        (disk / 'Users/Shared').mkdir()
        text = subprocess.run([base / 'test', disk], check=True, capture_output=True, text=True).stdout
        print(text, end='')
        wrong = [str(path) for path, size in files.items() if path.stat().st_size != size]
        assert not wrong, wrong
        assert text.count('status 0') == 2
        # Once only: what macOS writes afterwards stays.
        again = next(path for path in files if path.name == 'index.db.wal')
        again.write_bytes(b'y' * 1288)
        assert subprocess.run([base / 'test', disk], check=True, capture_output=True, text=True).stdout == ''
        assert again.stat().st_size == 1288
    print('PASS: indexes are emptied once, longer search logs and other files stay')


if __name__ == '__main__':
    sys.exit(main())
