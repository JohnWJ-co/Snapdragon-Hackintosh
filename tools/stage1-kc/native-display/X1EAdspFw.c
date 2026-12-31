/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * X1EAdspFw.c: Read-only XNU BSD VFS firmware reader for Qualcomm X1E80100 ADSP
 * images (qcadsp8380.mbn & adsp_dtbs.elf stored under /private/var/firmware/...).
 * Adapted from BSD-2-Clause-Patent UniXNU-sheng/package/AdspFirmware.c (VFS path).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/proc.h>
struct nameidata;
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>
#include <sys/kauth.h>
#include <sys/errno.h>
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <stddef.h>

int x1e_adsp_fw_open(const char *path, void **handle, uint64_t *size);
int x1e_adsp_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void x1e_adsp_fw_close(void *handle);

struct x1e_adsp_fw {
    vnode_t vnode;
};

int x1e_adsp_fw_open(const char *path, void **handle, uint64_t *size)
{
    if (!path || !handle || !size)
        return EINVAL;
    struct x1e_adsp_fw *fw = IOMallocZero(sizeof(*fw));
    if (!fw)
        return ENOMEM;

    vfs_context_t ctx = vfs_context_kernel();
    int error = vnode_open(path, FREAD, 0, 0, &fw->vnode, ctx);
    if (!error) {
        struct vnode_attr va;
        VATTR_INIT(&va);
        VATTR_WANTED(&va, va_type);
        VATTR_WANTED(&va, va_data_size);
        error = vnode_getattr(fw->vnode, &va, ctx);
        if (!error && VATTR_IS_SUPPORTED(&va, va_type) && va.va_type == VDIR) {
            // Host persist lookup probes paths that may be directories; never
            // expose directory contents as a regular read-only file.
            vnode_close(fw->vnode, FREAD, ctx);
            fw->vnode = NULLVP;
            error = EISDIR;
        } else if (error || !VATTR_IS_SUPPORTED(&va, va_data_size) || !va.va_data_size) {
            vnode_close(fw->vnode, FREAD, ctx);
            fw->vnode = NULLVP;
            if (!error)
                error = EFTYPE;
        } else {
            *size = va.va_data_size;
        }
    }
    if (error) {
        IOFree(fw, sizeof(*fw));
        return error;
    }
    *handle = fw;
    return 0;
}

int x1e_adsp_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
    struct x1e_adsp_fw *fw = (struct x1e_adsp_fw *)handle;
    if (!fw || !fw->vnode || (!to && length))
        return EINVAL;
    vfs_context_t ctx = vfs_context_kernel();
    uint8_t *out = (uint8_t *)to;
    while (length) {
        const int want = length > (1u << 28) ? (1 << 28) : (int)length;
        int resid = want;
        const int error = vn_rdwr(UIO_READ, fw->vnode, (caddr_t)out, want, (off_t)offset,
                                  UIO_SYSSPACE, IO_NOAUTH,
                                  vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
        if (error)
            return error;
        if (resid == want)
            return EIO;
        out += (size_t)(want - resid);
        offset += (uint64_t)(want - resid);
        length -= (size_t)(want - resid);
    }
    return 0;
}

void x1e_adsp_fw_close(void *handle)
{
    struct x1e_adsp_fw *fw = (struct x1e_adsp_fw *)handle;
    if (!fw)
        return;
    if (fw->vnode)
        vnode_close(fw->vnode, FREAD, vfs_context_kernel());
    IOFree(fw, sizeof(*fw));
}
