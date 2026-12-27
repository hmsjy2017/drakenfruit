// SPDX-License-Identifier: BSD-2-Clause-Patent
// ADSP firmware from a file on the Data volume.
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <sys/uio.h>
#include <sys/fcntl.h>

int sheng_fw_open(const char *path, void **handle, uint64_t *size);
int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length);
void sheng_fw_close(void *handle);

int sheng_fw_open(const char *path, void **handle, uint64_t *size)
{
  vfs_context_t context = vfs_context_kernel();
  struct vnode_attr attributes;
  vnode_t file = NULLVP;
  int error = vnode_open(path, FREAD, 0, 0, &file, context);
  if (error) return error;
  VATTR_INIT(&attributes);
  VATTR_WANTED(&attributes, va_data_size);
  error = vnode_getattr(file, &attributes, context);
  if (error) { vnode_close(file, FREAD, context); return error; }
  *size = attributes.va_data_size;
  *handle = file;
  return 0;
}

int sheng_fw_read(void *handle, uint64_t offset, void *to, size_t length)
{
  int left = 0;
  const int error = vn_rdwr(UIO_READ, handle, to, (int)length, (off_t)offset, UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(vfs_context_kernel()), &left,
                            vfs_context_proc(vfs_context_kernel()));
  return error ? error : left ? EIO : 0;
}

void sheng_fw_close(void *handle) { vnode_close(handle, FREAD, vfs_context_kernel()); }
