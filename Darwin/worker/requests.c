#include "worker/arena.h"
#include "worker/shim.h"

#include <mach/mach_init.h>
#include <mach/memory_object_types.h>
#include <mach/vm_inherit.h>
#include <mach/vm_prot.h>

// Functions of the system that reach the kernel with a message, and so read and write memory of the program themselves.

static kern_return_t shim_vm_allocate(vm_map_t task, vm_address_t *address, vm_size_t size, int flags) {
    mach_vm_address_t place = *address;
    kern_return_t result = shim_mach_vm_allocate(task, &place, size, flags);
    if (result == KERN_SUCCESS) {
        *address = place;
    }
    return result;
}
WORKER_SHIM(vm_allocate)

static kern_return_t shim_vm_map(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size, mach_vm_offset_t mask,
                                 int flags, mem_entry_name_port_t object, memory_object_offset_t offset, boolean_t copy,
                                 vm_prot_t protection, vm_prot_t maximum, vm_inherit_t inheritance) {
    mach_vm_address_t place = *address;
    kern_return_t result =
        guest_vm_map(task, &place, size, mask, flags, object, offset, copy, protection, maximum, inheritance);
    if (result == KERN_SUCCESS) {
        *address = place;
    }
    return result;
}
WORKER_SHIM(vm_map)

static kern_return_t shim_mach_vm_map(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size,
                                      mach_vm_offset_t mask, int flags, mem_entry_name_port_t object,
                                      memory_object_offset_t offset, boolean_t copy, vm_prot_t protection,
                                      vm_prot_t maximum, vm_inherit_t inheritance) {
    // Only for these arguments there is a system call.
    bool trap = object == MEMORY_OBJECT_NULL && maximum == VM_PROT_ALL && inheritance == VM_INHERIT_DEFAULT;
    return (trap ? guest_vm_map : shim_vm_map)(task, address, size, mask, flags, object, offset, copy, protection,
                                               maximum, inheritance);
}
WORKER_SHIM(mach_vm_map)

static kern_return_t shim_mach_vm_remap(vm_map_t task, mach_vm_address_t *address, mach_vm_size_t size,
                                        mach_vm_offset_t mask, int flags, vm_map_t source,
                                        mach_vm_address_t source_address, boolean_t copy, vm_prot_t *protection,
                                        vm_prot_t *maximum, vm_inherit_t inheritance) {
    mach_vm_address_t place = *address;
    vm_prot_t current, highest;
    kern_return_t result =
        guest_vm_remap(task, &place, size, mask, flags, source, source_address, copy, &current, &highest, inheritance);
    if (result == KERN_SUCCESS) {
        *address = place;
        *protection = current;
        *maximum = highest;
    }
    return result;
}
WORKER_SHIM(mach_vm_remap)
WORKER_SHIM_AS(vm_remap, shim_mach_vm_remap)
