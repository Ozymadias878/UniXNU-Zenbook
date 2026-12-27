/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* The Bluetooth chip's firmware files, from the Data volume. After WifiFirmware.c. */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <IOKit/IOLib.h>
#include "BluetoothFirmware.h"

/* Set by the first overlay mount, after every Data addon file is installed. */
extern volatile int native_gpu_addon_stage;

/* hpbtfw21.tlv, hpnv21g.b8c and their like: small letters and digits with one dot. */
static bool plain(const char *name)
{
	unsigned dots = 0, length = 0;
	for (; name[length]; ++length) {
		const char c = name[length];
		if (c == '.') ++dots;
		else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return false;
	}
	return length > 4 && length < 40 && dots == 1 && name[0] != '.';
}

int a14_bt_firmware_read(const char *name, uint8_t **data, size_t *size)
{
	*data = NULL;
	*size = 0;
	if (strncmp(name, "qca/", 4) || !plain(name + 4)) return ENOENT;
	if (native_gpu_addon_stage < 1) return EAGAIN;
	char path[96];
	snprintf(path, sizeof(path), "%s/%s", A14_BT_FIRMWARE_ROOT, name + 4);
	vfs_context_t ctx = vfs_context_kernel();
	vnode_t vp = NULL;
	int error = vnode_open(path, FREAD, 0, 0, &vp, ctx);
	if (error) return error;
	struct vnode_attr va;
	VATTR_INIT(&va);
	VATTR_WANTED(&va, va_data_size);
	error = vnode_getattr(vp, &va, ctx);
	if (!error && (vnode_vtype(vp) != VREG || !va.va_data_size || va.va_data_size > 1024 * 1024)) error = EINVAL;
	const size_t length = error ? 0 : (size_t)va.va_data_size;
	uint8_t *buffer = error ? NULL : IOMallocData(length);
	if (!error && !buffer) error = ENOMEM;
	if (!error) {
		int resid = 0;
		error = vn_rdwr(UIO_READ, vp, (caddr_t)buffer, (int)length, 0, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx), &resid,
		    vfs_context_proc(ctx));
		if (!error && resid) error = EIO;
	}
	vnode_close(vp, FREAD, ctx);
	if (error) {
		if (buffer) IOFreeData(buffer, length);
		return error;
	}
	*data = buffer;
	*size = length;
	return 0;
}
