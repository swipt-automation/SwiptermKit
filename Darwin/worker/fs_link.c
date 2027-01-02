#include "shared/fs_client.h"

#include "broker/protocol.h"
#include "shared/mach_vm_compat.h"
#include "worker/process.h"

#include <mach/mach.h>
#include <unistd.h>

#include "shared/kernel_errno.h"

int fs_link_connect(dev_t device, const char *, fs_link *link) {
    darwin_fs_attachment fs;
    int error = darwin_client_fs_attach(worker_process.broker, device, &fs);
    if (error) {
        return -error;
    }
    mach_vm_address_t shm = 0, offsets = 0, ring = 0;
    kern_return_t result = mach_vm_map(mach_task_self(), &shm, fs.shm_size, 0, VM_FLAGS_ANYWHERE, fs.shm_ro_entry, 0,
                                       false, VM_PROT_READ, VM_PROT_READ, VM_INHERIT_NONE);
    if (result == KERN_SUCCESS) {
        result = mach_vm_map(mach_task_self(), &offsets, FS_OFFSETS_SIZE, 0, VM_FLAGS_ANYWHERE, fs.offsets_entry, 0,
                             false, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    }
    if (result == KERN_SUCCESS) {
        result = mach_vm_map(mach_task_self(), &ring, fs.ring_size, 0, VM_FLAGS_ANYWHERE, fs.ring_rw_entry, 0, false,
                             VM_PROT_READ | VM_PROT_WRITE, VM_PROT_READ | VM_PROT_WRITE, VM_INHERIT_NONE);
    }
    mach_port_deallocate(mach_task_self(), fs.shm_ro_entry);
    mach_port_deallocate(mach_task_self(), fs.offsets_entry);
    mach_port_deallocate(mach_task_self(), fs.ring_rw_entry);
    if (result != KERN_SUCCESS) {
        if (shm) {
            mach_vm_deallocate(mach_task_self(), shm, fs.shm_size);
        }
        if (offsets) {
            mach_vm_deallocate(mach_task_self(), offsets, FS_OFFSETS_SIZE);
        }
        HOST_CALL((close)(fs.doorbell_fd));
        HOST_CALL((close)(fs.vnode_fd));
        HOST_CALL((close)(fs.image_ro_fd));
        return -ENOMEM;
    }
    *link = (fs_link){
        .shm = (fs_shm_header *)shm,
        .shm_size = fs.shm_size,
        .offsets = (_Atomic int64_t *)offsets,
        .ring = (fs_ring_header *)ring,
        .ring_size = fs.ring_size,
        .doorbell_fd = fs.doorbell_fd,
        .vnode_fd = fs.vnode_fd,
        .image_fd = fs.image_ro_fd,
    };
    return 0;
}
